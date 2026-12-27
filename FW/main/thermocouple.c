/* MAX31856 thermocouple converter driver.
 *
 * A thermocouple produces only microvolts per degree, and only relative to
 * the temperature of the point where it connects to the board (the "cold
 * junction"). The chip amplifies that voltage, measures its own temperature
 * to compensate for the cold junction, and linearises the result. This
 * driver configures it, starts conversions and decodes the registers.
 *
 * SPI protocol: the first byte is a register address, 00h..0Fh to read or
 * 80h..8Fh to write; data bytes follow, and the address increments by itself
 * while CS stays low.
 *
 * The last byte of a write is lost: on the real board the chip never stored
 * it, whether 1 or 2 data bytes were sent and however long CS was held. So
 * every write here is one register longer than needed, and the extra one gets
 * the value it has anyway, which makes it harmless if it does arrive. */

#include "thermocouple.h"

#include <stdlib.h>
#include <string.h>
#include "esp_check.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "tc";

/* The chip allows 5 MHz; 1 MHz is plenty for 17 bytes a second. */
#define TC_CLOCK_HZ     1000000

#define REG_CR0         0x00
#define REG_CR1         0x01
#define REG_CJTH        0x0A    /* cold junction, 2 bytes */
#define REG_LTCBH       0x0C    /* hot junction, 3 bytes */
#define REG_SR          0x0F
#define ADDR_WRITE      0x80    /* added to the address to write */

/* CR0: normally off (bit 7 = 0), internal cold junction on (bit 3 = 0),
 * comparator fault mode (bit 2 = 0): fault bits follow the fault and clear
 * by themselves. Open-circuit test 01 is for a source resistance below 5 k
 * (the board has 2 x 100 ohm in series); in one-shot mode it runs with every
 * conversion. */
#define CR0_1SHOT       (1U << 6)
#define CR0_OCFAULT_01  (1U << 4)
#define CR0_50HZ        (1U << 0)
#define CR0_CONFIG      (CR0_OCFAULT_01 | CR0_50HZ)

/* CR1: 16 samples averaged (AVGSEL = 100), K type (0011). */
#define CR1_CONFIG      0x43

/* Fault mask register: all masked, its default. The FAULT pin is not used. */
#define MASK_CONFIG     0xFF

/* Conversion time, 50 Hz one-shot: 169 ms (max 185) for the first sample and
 * 40 ms for each of the 15 others, 769 ms typical and about 785 ms at most.
 * Later than this, a conversion that has not ended is an error. */
#define TC_CONV_MAX_MS  950

/* The handle type tc_handle_t in the header is a pointer to this struct,
 * which only this file can see inside ("opaque handle"). */
struct tc_dev_s {
    spi_device_handle_t spi;
    gpio_num_t          cs_gpio;
    bool                configured;
    bool                started;    /* a conversion was started, not yet read */
    int64_t             start_us;
};

/* One transfer: address byte, then len data bytes out of tx or into rx. */
static esp_err_t transfer(tc_handle_t dev, uint8_t addr, const uint8_t *tx,
                          uint8_t *rx, size_t len)
{
    uint8_t out[1 + TC_REG_COUNT] = { addr };
    uint8_t in[1 + TC_REG_COUNT]  = { 0 };
    if (tx != NULL) {
        memcpy(&out[1], tx, len);
    }
    spi_transaction_t t = {
        .length    = (1 + len) * 8,
        .tx_buffer = out,
        .rx_buffer = in,
    };
    /* Polling: 17 bytes take 0.14 ms, not worth sleeping for. */
    esp_err_t err = spi_device_polling_transmit(dev->spi, &t);
    if (err == ESP_OK && rx != NULL) {
        memcpy(rx, &in[1], len);    /* in[0] was clocked in with the address */
    }
    return err;
}

/* Our settings read back correctly? A missing chip reads as all 0 or all 1,
 * and a chip that lost power is back at its defaults, so both fail this. */
static bool config_ok(const uint8_t *regs)
{
    return (regs[REG_CR0] & ~CR0_1SHOT) == CR0_CONFIG && regs[REG_CR1] == CR1_CONFIG;
}

static esp_err_t configure(tc_handle_t dev)
{
    /* CR0 and CR1, then the mask register as the extra byte. */
    const uint8_t cfg[3] = { CR0_CONFIG, CR1_CONFIG, MASK_CONFIG };
    uint8_t back[2] = { 0 };
    ESP_RETURN_ON_ERROR(transfer(dev, REG_CR0 | ADDR_WRITE, cfg, NULL, sizeof(cfg)),
                        TAG, "write");
    ESP_RETURN_ON_ERROR(transfer(dev, REG_CR0, NULL, back, 2), TAG, "read");
    dev->configured = config_ok(back);
    if (!dev->configured) {
        /* All 00 or all ff: no chip. Anything else: it answers, but did not
         * take the settings. */
        ESP_LOGW(TAG, "CS=GPIO%d: MAX31856 setup failed, CR0=0x%02x (want 0x%02x) "
                      "CR1=0x%02x (want 0x%02x)",
                 (int)dev->cs_gpio, back[0], CR0_CONFIG, back[1], CR1_CONFIG);
        return ESP_ERR_INVALID_RESPONSE;
    }
    ESP_LOGI(TAG, "MAX31856 on CS=GPIO%d ready", (int)dev->cs_gpio);
    return ESP_OK;
}

esp_err_t tc_add(spi_host_device_t host, gpio_num_t cs_gpio, tc_handle_t *out_handle)
{
    if (out_handle == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    struct tc_dev_s *dev = calloc(1, sizeof(*dev));
    if (dev == NULL) {
        return ESP_ERR_NO_MEM;
    }

    spi_device_interface_config_t cfg = {
        .clock_speed_hz   = TC_CLOCK_HZ,
        .mode             = 1,      /* the chip needs CPHA = 1; either CPOL */
        .spics_io_num     = cs_gpio,
        .queue_size       = 1,
        /* Holds CS low a little past the last clock edge. */
        .cs_ena_posttrans = 1,
    };
    esp_err_t err = spi_bus_add_device(host, &cfg, &dev->spi);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "spi_bus_add_device(CS=%d) failed: %s",
                 (int)cs_gpio, esp_err_to_name(err));
        free(dev);
        return err;
    }
    dev->cs_gpio = cs_gpio;
    *out_handle  = dev;

    configure(dev);     /* a failure is logged there and retried by tc_start */
    return ESP_OK;
}

esp_err_t tc_start(tc_handle_t dev)
{
    if (dev == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    dev->started = false;
    if (!dev->configured) {
        esp_err_t err = configure(dev);
        if (err != ESP_OK) {
            return err;
        }
    }
    /* The conversion begins when CS goes high after this write. CR1 is the
     * extra byte; it keeps its value. */
    const uint8_t cmd[2] = { CR0_CONFIG | CR0_1SHOT, CR1_CONFIG };
    uint8_t back = 0;
    ESP_RETURN_ON_ERROR(transfer(dev, REG_CR0 | ADDR_WRITE, cmd, NULL, sizeof(cmd)), TAG, "start");
    dev->start_us = esp_timer_get_time();
    /* 1SHOT must read back as set. If the write got lost it reads 0, which
     * later would look like a finished conversion with a new result. */
    ESP_RETURN_ON_ERROR(transfer(dev, REG_CR0, NULL, &back, 1), TAG, "start");
    if (back != cmd[0]) {
        ESP_LOGW(TAG, "CS=GPIO%d: conversion did not start (CR0=0x%02x)",
                 (int)dev->cs_gpio, back);
        return ESP_ERR_INVALID_RESPONSE;
    }
    dev->started = true;
    return ESP_OK;
}

/* value / 2^shift degrees -> centi-degrees, rounded to nearest. */
static int32_t to_centi(int32_t value, int shift)
{
    int32_t n    = value * 100;
    int32_t half = 1 << (shift - 1);
    return (n >= 0) ? (n + half) >> shift : -((-n + half) >> shift);
}

static void decode(const uint8_t *regs, bool fresh, tc_reading_t *out)
{
    /* Hot junction: 19-bit two's complement in the top bits of 3 bytes,
     * 1/128 C per step. Put it at the top of an int32_t so that its sign bit
     * lands on the sign bit, then shift down (arithmetic) by 32 - 19 = 13.
     * Example: 06h 40h 00h -> 0x06400000 >> 13 = 12800 -> 100.00 C. */
    const uint8_t *t = &regs[REG_LTCBH];
    int32_t tc = (int32_t)(((uint32_t)t[0] << 24) | ((uint32_t)t[1] << 16) |
                           ((uint32_t)t[2] << 8)) >> 13;
    out->tc_cc = to_centi(tc, 7);

    /* Cold junction: 14 bits in the top of 2 bytes, 1/64 C per step. */
    const uint8_t *c = &regs[REG_CJTH];
    int32_t cj = (int16_t)(((uint16_t)c[0] << 8) | c[1]) >> 2;
    out->cj_cc = to_centi(cj, 6);

    out->faults = regs[REG_SR] & (TC_FAULT_OPEN | TC_FAULT_OVUV |
                                  TC_FAULT_TC_RANGE | TC_FAULT_CJ_RANGE);
    out->tc_valid = fresh && out->faults == 0;
    out->cj_valid = fresh && !(out->faults & TC_FAULT_CJ_RANGE);
}

esp_err_t tc_read(tc_handle_t dev, tc_reading_t *out)
{
    if (dev == NULL || out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));

    for (;;) {
        /* All registers in one transfer, so they belong together. */
        esp_err_t err = transfer(dev, REG_CR0, NULL, out->regs, TC_REG_COUNT);
        if (err != ESP_OK) {
            return err;
        }
        if (!config_ok(out->regs)) {
            if (dev->configured) {
                ESP_LOGW(TAG, "CS=GPIO%d: chip gone or reset (CR0=0x%02x CR1=0x%02x)",
                         (int)dev->cs_gpio, out->regs[REG_CR0], out->regs[REG_CR1]);
            }
            dev->configured = false;    /* tc_start() configures it again */
            return ESP_ERR_INVALID_RESPONSE;
        }

        /* The chip clears 1SHOT when the conversion ends. Until then the
         * temperature registers hold the previous result, which must not be
         * passed on as new. */
        bool fresh = dev->started && !(out->regs[REG_CR0] & CR0_1SHOT);

        /* Over/undervoltage suspends conversions, so 1SHOT may stay set: the
         * fault is the result, there is nothing to wait for. */
        if (fresh || (out->regs[REG_SR] & TC_FAULT_OVUV)) {
            decode(out->regs, fresh, out);
            dev->started = false;
            return ESP_OK;
        }
        if (!dev->started ||
            esp_timer_get_time() - dev->start_us > TC_CONV_MAX_MS * 1000LL) {
            return ESP_ERR_NOT_FINISHED;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

/* Several bits can be set at once; the first match in this order wins. */
const char *tc_fault_str(uint32_t faults)
{
    if (faults & TC_FAULT_OVUV) {
        return "over/undervoltage on the input";
    }
    if (faults & TC_FAULT_OPEN) {
        return "open circuit (no thermocouple)";
    }
    if (faults & TC_FAULT_TC_RANGE) {
        return "thermocouple out of range";
    }
    if (faults & TC_FAULT_CJ_RANGE) {
        return "cold junction out of range";
    }
    return "ok";
}
