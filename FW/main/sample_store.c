/* Ring buffer of the most recent SAMPLE_HISTORY samples, addressed by
 * absolute index.
 *
 * Every sample ever pushed gets the next absolute index 0, 1, 2, ... and
 * s_head is the count so far. The array slot is index % SAMPLE_HISTORY, so
 * once the ring is full each push overwrites the oldest sample. With
 * SAMPLE_HISTORY = 2048 and s_head = 5000:
 *
 *   indices 0..2951     overwritten, gone
 *   indices 2952..4999  still held; 4999 lives in slot 4999 % 2048 = 903
 *   index 5000          the next push (s_head)
 *
 * Callers only ever see absolute indices, never slot numbers. That lets a
 * browser say "give me everything from index 4990" and get exactly the
 * samples it has not seen yet, however many times the ring has wrapped.
 *
 * Writer: the sampling loop (push). Readers: HTTP requests (head, fetch).
 * They run in different tasks, hence the mutex. */

#include "sample_store.h"

#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "app_config.h"

static sample_t          s_ring[SAMPLE_HISTORY];
static uint32_t          s_head;    /* total pushed, never wraps in practice
                                       (2^32 samples at 1 Hz is ~136 years) */
static sensor_info_t     s_sensors[2];
static SemaphoreHandle_t s_lock;

void sample_store_init(void)
{
    s_head = 0;
    s_lock = xSemaphoreCreateMutex();
    configASSERT(s_lock != NULL);
}

void sample_store_push(const sample_t *s)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_ring[s_head % SAMPLE_HISTORY] = *s;
    s_head++;
    xSemaphoreGive(s_lock);
}

void sample_store_set_sensors(const sensor_info_t info[2])
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    memcpy(s_sensors, info, sizeof(s_sensors));
    xSemaphoreGive(s_lock);
}

void sample_store_get_sensors(sensor_info_t info[2])
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    memcpy(info, s_sensors, sizeof(s_sensors));
    xSemaphoreGive(s_lock);
}

uint32_t sample_store_head(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    uint32_t h = s_head;
    xSemaphoreGive(s_lock);
    return h;
}

size_t sample_store_fetch(uint32_t from, sample_t *out, size_t max_out,
                          uint32_t *first_index)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);

    /* Oldest index still in the ring. */
    uint32_t oldest = (s_head > SAMPLE_HISTORY) ? s_head - SAMPLE_HISTORY : 0;
    if (from < oldest) {
        from = oldest;       /* caller fell behind; give it what we still have */
    }

    size_t n = 0;
    while (from + n < s_head && n < max_out) {
        out[n] = s_ring[(from + n) % SAMPLE_HISTORY];
        n++;
    }

    xSemaphoreGive(s_lock);

    if (first_index != NULL) {
        *first_index = from;
    }
    return n;
}
