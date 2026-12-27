#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "driver/spi_master.h"
#include "driver/gpio.h"
#include "esp_err.h"

/* Fault bits. The MAX6675 can only report an open circuit; the MAX31855
 * distinguishes all three. */
#define TC_FAULT_OPEN_CIRCUIT   (1U << 0)
#define TC_FAULT_SHORT_GND      (1U << 1)
#define TC_FAULT_SHORT_VCC      (1U << 2)

typedef enum {
    TC_CHIP_MAX31855,   /* 32-bit frame, exposes the cold-junction sensor  */
    TC_CHIP_MAX6675,    /* 16-bit frame, no cold-junction readout, K-type  */
} tc_chip_t;

typedef struct {
    float    tc_celsius;        /* hot-junction (thermocouple) temperature  */
    float    internal_celsius;  /* cold junction; only if has_internal      */
    bool     has_internal;      /* false on MAX6675 - it never reports it   */
    uint32_t faults;            /* OR of TC_FAULT_*, 0 when healthy         */
    uint32_t raw;               /* raw frame, right-aligned, for debugging  */
} tc_reading_t;

typedef struct tc_dev_s *tc_handle_t;

/* Attach one converter to an already-initialised SPI bus. */
esp_err_t tc_add(spi_host_device_t host, gpio_num_t cs_gpio, tc_chip_t chip,
                 tc_handle_t *out_handle);

/* Read one measurement. Returns ESP_OK even when out->faults != 0;
   only bus-level problems produce an error. */
esp_err_t tc_read(tc_handle_t dev, tc_reading_t *out);

const char *tc_fault_str(uint32_t faults);
const char *tc_chip_name(tc_chip_t chip);
