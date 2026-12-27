#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* One measurement. Temperatures are stored as centi-degrees Celsius
 * (integers) rather than floats: the values come off the converter as exact
 * multiples of 0.25 C, and keeping them integral means neither the JSON
 * encoder nor the console formatter needs floating-point printf support. */
typedef struct {
    uint32_t t_ms;      /* milliseconds since boot */
    int32_t  t1_cc;     /* centi-degrees C, valid only if v1 */
    int32_t  t2_cc;
    int32_t  sp_cc;     /* controller target, valid only if vsp */
    uint16_t power_pm;  /* heater power applied, per mille */
    bool     v1;
    bool     v2;
    bool     vsp;
} sample_t;

void sample_store_init(void);

void sample_store_push(const sample_t *s);

/* Total number of samples ever pushed. Doubles as the absolute index of the
 * next sample, which is what the web client uses as its cursor. */
uint32_t sample_store_head(void);

/* Copy out up to max_out samples whose absolute index is >= from and which
 * are still held in the ring. Returns the number copied and reports the
 * absolute index of out[0] in *first_index. */
size_t sample_store_fetch(uint32_t from, sample_t *out, size_t max_out,
                          uint32_t *first_index);
