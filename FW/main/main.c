/* Entry point and the 1 Hz sampling loop.
 *
 * ESP-IDF starts FreeRTOS itself and then calls app_main() in a task of its
 * own ("main"). Here that task does the start-up in a deliberate order and
 * then never returns: it becomes the sampling loop, which is the clock of the
 * whole system. Each second it:
 *
 *   read TC1, TC2 (SPI), start their next conversions
 *       -> controller_tick() -> sample_store_push()
 *          (sets heater)        (for the web page)
 *       -> print one line, while the console's "log" command runs
 *
 * Other tasks running alongside, created by the modules they belong to:
 *   esp_timer task  heater.c switching, every 10 ms
 *   httpd task      web_server.c, answers the browser
 *   fan task        fan.c, talks to the fan inverter over RS485
 *   console task    console.c, commands on the USB serial port
 *   WiFi / event    wifi_sta.c, connection and reconnection */

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/spi_master.h"
#include "driver/gpio.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "esp_task_wdt.h"

#include "app_config.h"
#include "console.h"
#include "controller.h"
#include "fan.h"
#include "heater.h"
#include "profile_store.h"
#include "sample_store.h"
#include "thermocouple.h"
#include "web_server.h"
#include "wifi_sta.h"

static const char *TAG = "OWEN_CTRL";

#define CHIP_NAME       "MAX31856"

/* ---- pins of the ESP32-C3 board (HW/) ----------------------------------- */
#define PIN_MOSI        GPIO_NUM_4      /* SDI of both converters */
#define PIN_MISO        GPIO_NUM_5      /* SDO of both converters */
#define PIN_SCLK        GPIO_NUM_7
#define PIN_CS_TC1      GPIO_NUM_6
#define PIN_CS_TC2      GPIO_NUM_8      /* strapping pin; its 10k CS pull-up
                                           is also what flashing needs */
#define SPI_HOST_TC     SPI2_HOST       /* the only free SPI on the C3 */

/* SSR drive through a MOSFET: high = heater on. The external pull-down keeps
 * the heater off while the pin floats in reset. */
#define PIN_HEATER      GPIO_NUM_10

/* Connected but not used yet, and left as they are after reset (inputs):
 *   IO1   PWM, door servo
 *   IO2   AUX1 (strapping pin)      IO3  AUX2
 * Used by fan.c: IO0 DERE (never drive it high, see there), IO20 RX, IO21 TX.
 * IO9 is the BOOT button, IO18/IO19 are USB (console and flashing). */

/* One loop pass per second. A conversion takes about 0.8 s, so it fits. */
#define SAMPLE_PERIOD_MS    1000

/* Above the HTTP server (5): the C3 has one core, and serving a page must
 * not delay the control loop. Below WiFi and the heater timer. */
#define LOOP_PRIORITY       6

/* Hardware bring-up aid: append registers 00h..0Fh of both converters to
 * every data line (console command "log"). Set to 0 for the plain output format. */
#define DIAG_RAW            0

/* Set up the SPI controller and its pins once; each converter is then added
 * to this bus as a separate device with its own CS pin (tc_add). The ESP-IDF
 * driver drives the right CS line low for each transaction. */
static void spi_bus_init(void)
{
    spi_bus_config_t bus = {
        .sclk_io_num     = PIN_SCLK,
        .miso_io_num     = PIN_MISO,
        .mosi_io_num     = PIN_MOSI,
        .quadwp_io_num   = -1,
        .quadhd_io_num   = -1,
        .max_transfer_sz = 1 + TC_REG_COUNT,
    };
    ESP_ERROR_CHECK(spi_bus_initialize(SPI_HOST_TC, &bus, SPI_DMA_DISABLED));
}

/* Render centi-degrees as a fixed-point decimal, or "nan" when not usable.
 * Integer math on purpose: this does not depend on whether the libc in use
 * has floating-point conversion compiled into printf. */
static void format_cc(char *buf, size_t len, int32_t hundredths, bool valid)
{
    if (!valid) {
        snprintf(buf, len, "nan");
        return;
    }
    /* Split into whole degrees and hundredths: 12345 -> "123" "." "45".
     * The sign is handled separately so -0.25 C (-25) prints as "-0.25";
     * with plain division it would lose its sign, since -25 / 100 == 0. */
    const char *sign = (hundredths < 0) ? "-" : "";
    int32_t mag = (hundredths < 0) ? -hundredths : hundredths;
    snprintf(buf, len, "%s%" PRId32 ".%02" PRId32, sign, mag / 100, mag % 100);
}

#if DIAG_RAW
static void print_regs(const uint8_t *regs)
{
    printf("  ");
    for (int i = 0; i < TC_REG_COUNT; i++) {
        printf("%02x", regs[i]);
    }
}
#endif

/* What the page shows next to a temperature, besides the temperature. */
static sensor_info_t sensor_info(esp_err_t err, const tc_reading_t *r)
{
    sensor_info_t s = {
        .cj_cc = r->cj_cc,
        .vcj   = r->cj_valid,
        .open  = r->faults & TC_FAULT_OPEN,
        .ovuv  = r->faults & TC_FAULT_OVUV,
    };
    if (err != ESP_OK) {
        s.error = (err == ESP_ERR_INVALID_RESPONSE) ? "no response" : "no data";
    } else if (r->faults & (TC_FAULT_TC_RANGE | TC_FAULT_CJ_RANGE)) {
        s.error = "out of range";
    }
    return s;
}

/* Log a sensor problem, once a second for as long as it lasts. */
static void log_sensor(const char *name, esp_err_t err, const tc_reading_t *r)
{
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "%s: %s", name, esp_err_to_name(err));
    } else if (r->faults) {
        ESP_LOGW(TAG, "%s: %s", name, tc_fault_str(r->faults));
    }
}

/* One line of measurements, under the heading that console.c prints.
 *
 * An open thermocouple spoils the hot junction only: the cold junction is
 * measured inside the converter and stays printable. Unusable values print as
 * "nan" to keep columns aligned. */
static void print_data_line(int64_t now_us, const tc_reading_t *r1,
                            const tc_reading_t *r2, const ctrl_status_t *cs)
{
    char t1[16], t2[16], c1[16], c2[16], sp[16];
    format_cc(t1, sizeof(t1), r1->tc_cc, r1->tc_valid);
    format_cc(c1, sizeof(c1), r1->cj_cc, r1->cj_valid);
    format_cc(t2, sizeof(t2), r2->tc_cc, r2->tc_valid);
    format_cc(c2, sizeof(c2), r2->cj_cc, r2->cj_valid);
    format_cc(sp, sizeof(sp), cs->sp_cc, cs->sp_valid);

    printf("%4" PRId64 ".%03" PRId64 " %8s %8s %8s %8s",
           now_us / 1000000, (now_us / 1000) % 1000, t1, c1, t2, c2);
    printf(" %8s %3u.%u", sp, cs->power_pm / 10u, cs->power_pm % 10u);
#if DIAG_RAW
    print_regs(r1->regs);
    print_regs(r2->regs);
#endif
    printf("\n");
}

void app_main(void)
{
    /* Heater off before anything else, including the log. */
    ESP_ERROR_CHECK(heater_init(PIN_HEATER));
    controller_init();

    ESP_LOGI(TAG, "start, sensors = %s", CHIP_NAME);

    sample_store_init();
    spi_bus_init();

    tc_handle_t tc1 = NULL;
    tc_handle_t tc2 = NULL;
    ESP_ERROR_CHECK(tc_add(SPI_HOST_TC, PIN_CS_TC1, &tc1));
    ESP_ERROR_CHECK(tc_add(SPI_HOST_TC, PIN_CS_TC2, &tc2));

    /* Only starts connecting. Nothing below waits for it: without a network,
     * measurement, control and console work all the same. */
    ESP_ERROR_CHECK(wifi_sta_start());
    /* Needs NVS, which wifi_sta_start() has just set up. Not fatal: without
     * profiles, measurement and manual power still work. */
    esp_err_t perr = profile_store_init();
    if (perr != ESP_OK) {
        ESP_LOGE(TAG, "profiles not available: %s", esp_err_to_name(perr));
    }
    /* The saved controller parameters; the defaults are already in use. */
    ctrl_params_t params;
    ctrl_params_load(&params);
    controller_set_params(&params);
    /* Needs NVS too, for the saved speed. Not fatal either: the
     * oven works without the fan control. */
    esp_err_t ferr = fan_init();
    if (ferr != ESP_OK) {
        ESP_LOGE(TAG, "fan control not available: %s", esp_err_to_name(ferr));
    }
    ESP_ERROR_CHECK(web_server_start(CHIP_NAME, SAMPLE_PERIOD_MS));

    /* If this loop stops, heater.c fails off after 3 s on its own; as a
     * second line the loop is watched with panic enabled, so a hang resets
     * the chip and releases the heater pin to its pull-down. Reconfigured
     * here rather than in sdkconfig, where the watchdog only prints. */
    const esp_task_wdt_config_t wdt = {
        .timeout_ms     = 5000,     /* 5 missed 1 s passes */
        /* Also watch the idle task of every core: if some task hogs a CPU
         * and starves everything else, that resets the chip as well. */
        .idle_core_mask = (1u << CONFIG_FREERTOS_NUMBER_OF_CORES) - 1,
        .trigger_panic  = true,
    };
    ESP_ERROR_CHECK(esp_task_wdt_reconfigure(&wdt));
    ESP_ERROR_CHECK(esp_task_wdt_add(NULL));

    vTaskPrioritySet(NULL, LOOP_PRIORITY);

    /* First conversions, read by the first pass a second later. A chip that
     * does not answer is reported by tc_read(). */
    tc_start(tc1);
    tc_start(tc2);

    /* Last, as it silences the log: a boot problem is still shown. */
    esp_err_t kerr = console_start();
    if (kerr != ESP_OK) {
        ESP_LOGE(TAG, "console not available: %s", esp_err_to_name(kerr));
    }

    /* ---- the sampling loop: one pass per second, forever ---- */
    TickType_t next = xTaskGetTickCount();
    xTaskDelayUntil(&next, pdMS_TO_TICKS(SAMPLE_PERIOD_MS));
    for (;;) {
        /* 1. Collect the conversions started one pass ago and start the next
         * ones. Both chips convert at the same time; only the SPI transfers
         * take turns. So a reading is the average over most of the past
         * second. */
        tc_reading_t r1 = {0}, r2 = {0};
        esp_err_t e1 = tc_read(tc1, &r1);
        esp_err_t e2 = tc_read(tc2, &r2);
        tc_start(tc1);
        tc_start(tc2);

        /* One time stamp for this pass, used by the controller, the sample
         * store and the console alike, so they all agree. */
        int64_t now_us = esp_timer_get_time();

        uint32_t now_ms = (uint32_t)(now_us / 1000);

        /* 2. Control: only TC1 is used; this also sets the heater. */
        ctrl_status_t cs;
        controller_tick(now_ms, r1.tc_cc, r1.tc_valid, &cs);

        /* 3. Record for the web page. (&(sample_t){...} is a C99 compound
         * literal: a temporary struct built in place.) */
        sample_store_push(&(sample_t){
            .t_ms  = now_ms,
            .t1_cc = r1.tc_cc, .v1 = r1.tc_valid,
            .t2_cc = r2.tc_cc, .v2 = r2.tc_valid,
            .sp_cc = cs.sp_cc, .vsp = cs.sp_valid,
            .power_pm = cs.power_pm,
        });
        const sensor_info_t info[2] = { sensor_info(e1, &r1), sensor_info(e2, &r2) };
        sample_store_set_sensors(info);

        /* 4. Console, only while its "log" command runs. */
        if (console_log_enabled()) {
            print_data_line(now_us, &r1, &r2, &cs);
            log_sensor("TC1", e1, &r1);
            log_sensor("TC2", e2, &r2);
        }

        /* 5. Tell the watchdog this task is alive. Missing this for 5 s
         * (a hang anywhere above) resets the chip. */
        esp_task_wdt_reset();

        /* Absolute deadline, so the period does not drift with read time:
         * the wait is "until next + 1 s", not "1 s from now", so a pass that
         * took 30 ms still starts the next one exactly 1 s after this one. */
        xTaskDelayUntil(&next, pdMS_TO_TICKS(SAMPLE_PERIOD_MS));
    }
}
