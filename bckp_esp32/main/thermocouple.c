/* Thermocouple converter driver (MAX6675 / MAX31855).
 *
 * A thermocouple produces only microvolts per degree, and only relative to
 * the temperature of the point where it connects to the board (the "cold
 * junction"). These chips amplify that voltage, measure their own
 * temperature to compensate for the cold junction, and hand out the result
 * as a ready-made digital number over SPI. All this driver does is read the
 * bits and decode them.
 *
 * A read in three steps: clock the frame in (tc_read), sanity-check it, and
 * decode it according to the chip type (decode_max6675 / decode_max31855). */

#include "thermocouple.h"

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include "esp_log.h"

static const char *TAG = "tc";

/* Both parts are read-only: they ignore any input and shift one frame out of
 * SO while CS is low. Data changes on the falling edge of SCK, so the master
 * samples on the rising edge - SPI mode 0. 1 MHz is well inside the 4.3 MHz
 * (MAX6675) / 5 MHz (MAX31855) ceiling and stays clean on hand-wired setups. */
#define TC_CLOCK_HZ     1000000

/* MAX31855, 32-bit frame:
 *   D31..D18  14-bit signed hot junction, 0.25 C/LSB
 *   D17       reserved (always 0)
 *   D16       fault summary
 *   D15..D4   12-bit signed cold junction, 0.0625 C/LSB
 *   D3        reserved (always 0)
 *   D2..D0    SCV / SCG / OC fault detail
 *
 * MAX6675, 16-bit frame:
 *   D15       dummy (always 0)
 *   D14..D3   12-bit unsigned temperature, 0.25 C/LSB, 0..1023.75 C
 *   D2        open-circuit flag
 *   D1        device id (always 0)
 *   D0        tri-state
 */
#define M31855_FAULT_SUMMARY    (1U << 16)
#define M31855_FAULT_DETAIL     0x7U
#define M31855_RESERVED         ((1U << 17) | (1U << 3))
#define M6675_OPEN_CIRCUIT      (1U << 2)
#define M6675_RESERVED          ((1U << 15) | (1U << 1))

/* The handle type tc_handle_t in the header is a pointer to this struct,
 * which only this file can see inside ("opaque handle"), so callers cannot
 * depend on its fields. */
struct tc_dev_s {
    spi_device_handle_t spi;
    gpio_num_t          cs_gpio;
    tc_chip_t           chip;
};

const char *tc_chip_name(tc_chip_t chip)
{
    return (chip == TC_CHIP_MAX6675) ? "MAX6675" : "MAX31855";
}

esp_err_t tc_add(spi_host_device_t host, gpio_num_t cs_gpio, tc_chip_t chip,
                 tc_handle_t *out_handle)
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
        .mode             = 0,
        .spics_io_num     = cs_gpio,
        .queue_size       = 1,
        /* Guarantees the minimum CS-high time between back-to-back reads
         * of the two converters. */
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
    dev->chip    = chip;
    *out_handle  = dev;
    ESP_LOGI(TAG, "%s on CS=GPIO%d ready", tc_chip_name(chip), (int)cs_gpio);
    return ESP_OK;
}

static void decode_max31855(uint32_t raw, tc_reading_t *out)
{
    /* Shift the 14-bit field down to bit 0 and mask it off. It is two's
     * complement, but only 14 bits wide, so its sign bit (0x2000) is not
     * the sign bit of an int32_t. Sign-extend by hand: a 14-bit value with
     * the top bit set means value - 2^14. E.g. 0x3FFC -> 16380 - 16384 = -4,
     * times 0.25 = -1.00 C. */
    int32_t tc = (int32_t)(raw >> 18) & 0x3FFF;
    if (tc & 0x2000) {
        tc -= 0x4000;
    }
    out->tc_celsius = (float)tc * 0.25f;

    /* Same idea for the 12-bit cold-junction field: sign bit 0x800, 2^12. */
    int32_t cj = (int32_t)(raw >> 4) & 0xFFF;
    if (cj & 0x800) {
        cj -= 0x1000;
    }
    out->internal_celsius = (float)cj * 0.0625f;
    out->has_internal     = true;

    if (raw & M31855_FAULT_SUMMARY) {
        out->faults = raw & M31855_FAULT_DETAIL;
        /* Fault flagged but no detail bit set: report it rather than hide it. */
        if (out->faults == 0) {
            out->faults = M31855_FAULT_DETAIL;
        }
    }
}

static void decode_max6675(uint32_t raw, tc_reading_t *out)
{
    /* Unsigned: the MAX6675 cannot represent temperatures below 0 C.
     * Bits 14..3 hold the value, so shift right by 3 and keep 12 bits.
     * Example: raw 0x0C80 -> 0x0C80 >> 3 = 0x190 = 400 -> 400 * 0.25 = 100 C. */
    out->tc_celsius       = (float)((raw >> 3) & 0xFFF) * 0.25f;
    out->internal_celsius = 0.0f;
    out->has_internal     = false;   /* no cold-junction readout on this part */

    if (raw & M6675_OPEN_CIRCUIT) {
        out->faults = TC_FAULT_OPEN_CIRCUIT;
    }
}

esp_err_t tc_read(tc_handle_t dev, tc_reading_t *out)
{
    if (dev == NULL || out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    const bool is_6675 = (dev->chip == TC_CHIP_MAX6675);
    const size_t nbytes = is_6675 ? 2 : 4;

    uint8_t rx[4] = {0};
    spi_transaction_t t = {
        .length    = nbytes * 8,
        .rxlength  = nbytes * 8,
        .rx_buffer = rx,
        .tx_buffer = NULL,   /* nothing to send, SI is not connected */
    };

    /* Polling: the CPU waits for the transfer instead of sleeping until an
     * interrupt. At most 32 bits at 1 MHz = 32 us, so there is little to
     * gain from sleeping. Returns when the frame is in rx[]. */
    esp_err_t err = spi_device_polling_transmit(dev->spi, &t);
    if (err != ESP_OK) {
        return err;
    }

    /* The chips send the most significant bit first, so rx[0] is the top
     * byte. Assemble big-endian into one right-aligned number:
     *   MAX6675  rx = {0x0C, 0x80}             -> raw = 0x00000C80
     *            (100 C)
     *   MAX31855 rx = {0x06, 0x40, 0x19, 0x00} -> raw = 0x06401900
     *            (100 C hot junction, 25 C cold junction) */
    uint32_t raw = 0;
    for (size_t i = 0; i < nbytes; i++) {
        raw = (raw << 8) | rx[i];
    }

    memset(out, 0, sizeof(*out));
    out->raw = raw;

    /* An all-zero or all-one frame means nobody is driving SO: wrong CS pin,
     * unpowered converter, or a broken MISO line. On the MAX6675 an all-zero
     * frame is technically also a valid 0.00 C, which an oven controller will
     * never legitimately see. */
    const uint32_t all_ones = is_6675 ? 0xFFFFU : 0xFFFFFFFFU;
    if (raw == 0 || raw == all_ones) {
        ESP_LOGW(TAG, "CS=GPIO%d: no response (raw=0x%08" PRIx32 ")",
                 (int)dev->cs_gpio, raw);
        return ESP_ERR_INVALID_RESPONSE;
    }

    /* Bits that always read back 0 on a healthy frame. If one is set, the
     * frame is not aligned with the converter: wrong chip type selected,
     * wrong SPI mode, or two devices driving SO at once. */
    const uint32_t reserved = is_6675 ? M6675_RESERVED : M31855_RESERVED;
    if (raw & reserved) {
        ESP_LOGW(TAG, "CS=GPIO%d: reserved bits set, frame misaligned for %s "
                      "(raw=0x%08" PRIx32 ")",
                 (int)dev->cs_gpio, tc_chip_name(dev->chip), raw);
    }

    if (is_6675) {
        decode_max6675(raw, out);
    } else {
        decode_max31855(raw, out);
    }
    return ESP_OK;
}

/* Several bits can be set at once; the first match in this order wins. */
const char *tc_fault_str(uint32_t faults)
{
    if (faults == 0) {
        return "ok";
    }
    if (faults & TC_FAULT_OPEN_CIRCUIT) {
        return "open circuit (no thermocouple)";
    }
    if (faults & TC_FAULT_SHORT_GND) {
        return "thermocouple shorted to GND";
    }
    if (faults & TC_FAULT_SHORT_VCC) {
        return "thermocouple shorted to VCC";
    }
    return "unspecified fault";
}
