#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "driver/spi_master.h"
#include "driver/gpio.h"
#include "esp_err.h"

/* MAX31856 thermocouple converter: K type, one-shot, 16 samples averaged,
 * 50 Hz filter, internal cold junction, comparator fault mode.
 *
 * Use, once per second for each converter: tc_read() the conversion started
 * a second ago, then tc_start() the next one. */

/* Fault bits, at their positions in the chip's fault status register (SR). */
#define TC_FAULT_OPEN       (1U << 0)   /* broken or missing thermocouple */
#define TC_FAULT_OVUV       (1U << 1)   /* input below 0 V or above VDD; the
                                           chip has one bit for both */
#define TC_FAULT_TC_RANGE   (1U << 6)   /* hot junction out of range, clamped */
#define TC_FAULT_CJ_RANGE   (1U << 7)   /* cold junction out of range, clamped */

#define TC_REG_COUNT        16

typedef struct {
    int32_t  tc_cc;         /* hot junction, centi-degrees C */
    int32_t  cj_cc;         /* cold junction, centi-degrees C */
    bool     tc_valid;      /* fresh result and no fault */
    bool     cj_valid;      /* fresh result, cold junction in range */
    uint32_t faults;        /* OR of TC_FAULT_*, 0 when healthy */
    uint8_t  regs[TC_REG_COUNT];    /* registers 00h..0Fh, for debugging */
} tc_reading_t;

typedef struct tc_dev_s *tc_handle_t;

/* Attach one converter to an already-initialised SPI bus. A chip that does
 * not answer is only logged: tc_read() then reports it every time, and
 * tc_start() keeps trying to configure it. */
esp_err_t tc_add(spi_host_device_t host, gpio_num_t cs_gpio, tc_handle_t *out_handle);

/* Start one conversion; it takes about 0.8 s. */
esp_err_t tc_start(tc_handle_t dev);

/* Read the result of the last tc_start(). Normally returns at once; if called
 * early it waits for the conversion to end.
 *   ESP_OK                    see the valid flags and faults in *out
 *   ESP_ERR_INVALID_RESPONSE  no chip, or it lost its configuration
 *   ESP_ERR_NOT_FINISHED      no conversion was started, or it never ended
 * On any error the valid flags are false. */
esp_err_t tc_read(tc_handle_t dev, tc_reading_t *out);

const char *tc_fault_str(uint32_t faults);
