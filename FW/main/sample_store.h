#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* One measurement. Temperatures are stored as centi-degrees Celsius
 * (integers) rather than floats: neither the JSON encoder nor the console
 * formatter then needs floating-point printf support. The converter's
 * 1/128 C steps are rounded to 0.01 C, far below its noise. */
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

/* State of one converter besides its temperature. Only the latest is kept, for
 * the cards on the page; there is no history of it. */
typedef struct {
    int32_t     cj_cc;  /* cold junction, centi-degrees C, valid only if vcj */
    bool        vcj;
    bool        open;   /* open circuit */
    bool        ovuv;   /* over- or undervoltage on the input */
    const char *error;  /* any other problem, constant text; NULL = none */
} sensor_info_t;

void sample_store_init(void);

void sample_store_push(const sample_t *s);

/* Latest state of TC1 [0] and TC2 [1]. */
void sample_store_set_sensors(const sensor_info_t info[2]);
void sample_store_get_sensors(sensor_info_t info[2]);

/* Total number of samples ever pushed. Doubles as the absolute index of the
 * next sample, which is what the web client uses as its cursor. */
uint32_t sample_store_head(void);

/* Copy out up to max_out samples whose absolute index is >= from and which
 * are still held in the ring. Returns the number copied and reports the
 * absolute index of out[0] in *first_index. */
size_t sample_store_fetch(uint32_t from, sample_t *out, size_t max_out,
                          uint32_t *first_index);
