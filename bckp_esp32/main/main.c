/* Entry point and the 1 Hz sampling loop.
 *
 * ESP-IDF starts FreeRTOS itself and then calls app_main() in a task of its
 * own ("main"). Here that task does the start-up in a deliberate order and
 * then never returns: it becomes the sampling loop, which is the clock of the
 * whole system. Each second it:
 *
 *   read TC1, TC2 (SPI) -> controller_tick() -> sample_store_push()
 *                          (sets heater)        (for the web page)
 *                       -> print one console line
 *
 * Other tasks running alongside, created by the modules they belong to:
 *   esp_timer task  heater.c switching, every 10 ms
 *   httpd task      web_server.c, answers the browser
 *   WiFi / event    wifi_sta.c, connection and reconnection */

#include <inttypes.h>
#include <math.h>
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
#include "controller.h"
#include "heater.h"
#include "profile_store.h"
#include "sample_store.h"
#include "thermocouple.h"
#include "web_server.h"
#include "wifi_sta.h"

static const char *TAG = "OWEN_CTRL";

/* ---- which converter is actually on the board ---------------------------
 * Read the marking on the IC itself, not the module silkscreen or the seller
 * listing: boards sold as "MAX31855" very often carry a MAX6675.
 *
 *   1 = MAX6675     (MAX6675ISA)
 *   0 = MAX31855K   (MAX31855KASA)
 *
 * Getting this wrong is self-announcing: decoding a MAX6675 as a MAX31855
 * reports exactly 2x the real temperature, and the cold-junction column
 * tracks T/8 instead of the chip's die temperature.
 *
 * The MAX6675 has no cold-junction readout at all, so the T1cold/T2cold
 * columns only exist in the MAX31855 build. */
#define CHIP_IS_MAX6675     1

#if CHIP_IS_MAX6675
#  define SENSOR_CHIP   TC_CHIP_MAX6675
#  define HAVE_CJ       0
#else
#  define SENSOR_CHIP   TC_CHIP_MAX31855
#  define HAVE_CJ       1
#endif

/* SPI3 (VSPI) default IOMUX pins. Both converters share SCK and SO and are
 * selected one at a time by their own CS line. MOSI is left unconnected:
 * neither part has an input register. */
#define PIN_SCLK        GPIO_NUM_18
#define PIN_MISO        GPIO_NUM_19
#define PIN_CS_TC1      GPIO_NUM_5
#define PIN_CS_TC2      GPIO_NUM_4
#define SPI_HOST_TC     SPI3_HOST

/* SSR drive through a transistor: high = heater on. GPIO23 is the VSPI MOSI
 * pin, unused here since the converters are read-only. It needs an external
 * pull-down (10k) so the heater stays off while the pin floats in reset. */
#define PIN_HEATER      GPIO_NUM_23

/* One loop pass per second. The MAX6675 needs ~220 ms per conversion, so
 * reading faster would only return the same value again. */
#define SAMPLE_PERIOD_MS    1000

/* Hardware bring-up aid: append the raw frames to every data line and run a
 * stability burst at start-up. Set to 0 for the plain output format. */
#define DIAG_RAW            0

/* Set up the SPI controller and its pins once; each converter is then added
 * to this bus as a separate device with its own CS pin (tc_add). The ESP-IDF
 * driver drives the right CS line low for each transaction. */
static void spi_bus_init(void)
{
    spi_bus_config_t bus = {
        .sclk_io_num     = PIN_SCLK,
        .miso_io_num     = PIN_MISO,
        .mosi_io_num     = -1,          /* read-only devices */
        .quadwp_io_num   = -1,
        .quadhd_io_num   = -1,
        .max_transfer_sz = 4,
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

/* Float C -> integer centi-degrees. Exact for converter readings, which are
 * multiples of 0.25 C; lroundf only guards against float representation. */
static int32_t to_centi(float celsius)
{
    return (int32_t)lroundf(celsius * 100.0f);
}

static void format_temp(char *buf, size_t len, float celsius, bool valid)
{
    format_cc(buf, len, to_centi(celsius), valid);
}

#if DIAG_RAW
/* Read both converters repeatedly and dump the raw frames. Three things are
 * visible here at a glance:
 *   - a value that jumps between passes means noise, not a decode bug;
 *   - a "reserved bits set" warning means the wrong chip type is selected;
 *   - raw1 bit-identical to raw2 on every pass means both CS lines are
 *     selecting the same chip (or are shorted together).
 */
static void diag_burst(tc_handle_t tc1, tc_handle_t tc2)
{
    printf("# diag: %s, 8 passes of raw frames\n", tc_chip_name(SENSOR_CHIP));
    printf("# pass raw1          T1     flt1  raw2          T2     flt2\n");
    for (int i = 0; i < 8; i++) {
        tc_reading_t r1 = {0}, r2 = {0};
        esp_err_t e1 = tc_read(tc1, &r1);
        esp_err_t e2 = tc_read(tc2, &r2);
        char t1[16], t2[16];
        format_temp(t1, sizeof(t1), r1.tc_celsius, e1 == ESP_OK);
        format_temp(t2, sizeof(t2), r2.tc_celsius, e2 == ESP_OK);
        printf("  %4d 0x%08" PRIx32 " %9s %5" PRIu32 "  0x%08" PRIx32 " %9s %5" PRIu32 "\n",
               i, r1.raw, t1, r1.faults, r2.raw, t2, r2.faults);
        vTaskDelay(pdMS_TO_TICKS(250));
    }
    printf("# diag: end\n");
}
#endif

void app_main(void)
{
    /* Heater off before anything else, including the log. */
    ESP_ERROR_CHECK(heater_init(PIN_HEATER));
    controller_init();

    ESP_LOGI(TAG, "start, sensors = %s", tc_chip_name(SENSOR_CHIP));

    sample_store_init();
    spi_bus_init();

    tc_handle_t tc1 = NULL;
    tc_handle_t tc2 = NULL;
    ESP_ERROR_CHECK(tc_add(SPI_HOST_TC, PIN_CS_TC1, SENSOR_CHIP, &tc1));
    ESP_ERROR_CHECK(tc_add(SPI_HOST_TC, PIN_CS_TC2, SENSOR_CHIP, &tc2));

    /* Network first, so the log line carrying the URL appears before the data
     * stream starts scrolling. Sampling does not depend on it: if the access
     * point is down, measurement and console output carry on regardless. */
    ESP_ERROR_CHECK(wifi_sta_start());
    /* Needs NVS, which wifi_sta_start() has just set up. Not fatal: without
     * profiles, measurement and manual power still work. */
    esp_err_t perr = profile_store_init();
    if (perr != ESP_OK) {
        ESP_LOGE(TAG, "profiles not available: %s", esp_err_to_name(perr));
    }
    if (wifi_sta_wait_connected(15000)) {
        ESP_LOGI(TAG, "open http://%s:%d/ in a browser", wifi_sta_ip(), HTTP_PORT);
    } else {
        ESP_LOGW(TAG, "no WiFi yet; retrying in the background");
    }
    ESP_ERROR_CHECK(web_server_start(tc_chip_name(SENSOR_CHIP), SAMPLE_PERIOD_MS));

    /* First conversion after power-up takes up to ~220 ms (MAX6675) or
     * ~100 ms (MAX31855). */
    vTaskDelay(pdMS_TO_TICKS(300));

#if DIAG_RAW
    diag_burst(tc1, tc2);
#endif

#if HAVE_CJ
    printf("# time[s] T1[C] T1cold[C] T2[C] T2cold[C] SP[C] P[%%]\n");
#else
    printf("# time[s] T1[C] T2[C] SP[C] P[%%]\n");
#endif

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

    /* ---- the sampling loop: one pass per second, forever ---- */
    TickType_t next = xTaskGetTickCount();
    for (;;) {
        /* 1. Measure both channels. */
        tc_reading_t r1 = {0}, r2 = {0};
        esp_err_t e1 = tc_read(tc1, &r1);
        esp_err_t e2 = tc_read(tc2, &r2);

        /* One time stamp for this pass, used by the controller, the sample
         * store and the console alike, so they all agree. */
        int64_t now_us = esp_timer_get_time();

        /* A reading is usable only if the SPI read worked AND the chip
         * reported no thermocouple fault. */
        bool ok1 = (e1 == ESP_OK && r1.faults == 0);
        bool ok2 = (e2 == ESP_OK && r2.faults == 0);

        uint32_t now_ms = (uint32_t)(now_us / 1000);

        /* 2. Control: only TC1 is used; this also sets the heater. */
        ctrl_status_t cs;
        controller_tick(now_ms, to_centi(r1.tc_celsius), ok1, &cs);

        /* 3. Record for the web page. (&(sample_t){...} is a C99 compound
         * literal: a temporary struct built in place.) */
        sample_store_push(&(sample_t){
            .t_ms  = now_ms,
            .t1_cc = to_centi(r1.tc_celsius), .v1 = ok1,
            .t2_cc = to_centi(r2.tc_celsius), .v2 = ok2,
            .sp_cc = cs.sp_cc, .vsp = cs.sp_valid,
            .power_pm = cs.power_pm,
        });

        /* 4. Console line.
         *
         * A thermocouple fault invalidates the hot-junction reading only: on
         * the MAX31855 the cold-junction sensor is inside the converter and
         * keeps working, so it stays printable as long as the SPI read
         * succeeded. Unusable values print as "nan" to keep columns aligned. */
        char t1[16], t2[16], sp[16];
        format_temp(t1, sizeof(t1), r1.tc_celsius, ok1);
        format_temp(t2, sizeof(t2), r2.tc_celsius, ok2);
        format_cc(sp, sizeof(sp), cs.sp_cc, cs.sp_valid);

#if HAVE_CJ
        char c1[16], c2[16];
        format_temp(c1, sizeof(c1), r1.internal_celsius, e1 == ESP_OK);
        format_temp(c2, sizeof(c2), r2.internal_celsius, e2 == ESP_OK);
        printf("%4" PRId64 ".%03" PRId64 " %8s %9s %8s %9s",
               now_us / 1000000, (now_us / 1000) % 1000, t1, c1, t2, c2);
#else
        printf("%4" PRId64 ".%03" PRId64 " %8s %8s",
               now_us / 1000000, (now_us / 1000) % 1000, t1, t2);
#endif
        printf(" %8s %3u.%u", sp, cs.power_pm / 10u, cs.power_pm % 10u);
#if DIAG_RAW
        printf("  0x%08" PRIx32 " 0x%08" PRIx32, r1.raw, r2.raw);
#endif
        printf("\n");

        if (e1 == ESP_OK && r1.faults) {
            ESP_LOGW(TAG, "TC1: %s", tc_fault_str(r1.faults));
        }
        if (e2 == ESP_OK && r2.faults) {
            ESP_LOGW(TAG, "TC2: %s", tc_fault_str(r2.faults));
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
