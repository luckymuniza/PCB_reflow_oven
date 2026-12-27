#include "heater.h"

#include "esp_check.h"
#include "esp_timer.h"

#include "app_config.h"

static const char *TAG = "heater";

/* How time-proportioning works.
 *
 * A solid-state relay (SSR) can only be on or off, and a zero-cross SSR only
 * switches when the mains voltage passes through 0 V, i.e. at the boundary
 * between two half-cycles (every 10 ms at 50 Hz). So "60 % power" is made by
 * switching the heater on for 60 of every 100 half-cycles:
 *
 *   slot:   0 ........ 59 | 60 ........ 99 | 0 ........ 59 | 60 ...
 *   pin:    ON  (600 ms)  |  OFF (400 ms)  | ON            | OFF
 *           <------- one 1 s window ------->
 *
 * The timer fires every 10 ms and advances s_slot 0, 1, ... 99, 0, ...
 * The pin is high while s_slot < s_on_slots. Because the window is 1 s and
 * the oven reacts over tens of seconds, the oven only "sees" the average.
 *
 * The esp_timer is not synchronised to the mains, so a slot edge can fall
 * part-way through a half-cycle. That is fine: the SSR only acts at the next
 * zero crossing, so each window is off by at most one half-cycle (1 %), and
 * that error averages out over successive windows. */

#define SLOT_US         10000                               /* 50 Hz half-cycle */
#define SLOTS           (HEATER_PERIOD_MS * 1000 / SLOT_US) /* 100 slots */
#define HEATER_STALE_MS 3000

static gpio_num_t         s_pin;
static esp_timer_handle_t s_timer;

/* Written by heater_set(), read by the timer callback. Both are 32-bit, so
 * each read and write is a single access on this CPU. */
static volatile uint32_t s_on_slots;
static volatile uint32_t s_set_ms;

static uint32_t s_slot;     /* timer callback only */

static uint32_t ms_now(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

/* Timer callback, every SLOT_US. Runs in the esp_timer task, independently
 * of the sampling loop, which is what lets it notice that the loop stopped
 * calling heater_set(). */
static void slot_tick(void *arg)
{
    (void)arg;
    uint32_t on = s_on_slots;
    if (ms_now() - s_set_ms > HEATER_STALE_MS) {
        on = 0;     /* controller stopped updating: fail off */
    }
    gpio_set_level(s_pin, s_slot < on);
    s_slot = (s_slot + 1) % SLOTS;
}

esp_err_t heater_init(gpio_num_t pin)
{
    s_pin = pin;

    /* Low before the pin becomes an output, so it never drives high. */
    gpio_set_level(pin, 0);
    gpio_config_t io = {
        .pin_bit_mask = 1ULL << pin,
        .mode         = GPIO_MODE_OUTPUT,
        .pull_down_en = GPIO_PULLDOWN_ENABLE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&io), TAG, "gpio");

    /* s_on_slots starts at 0 (static), so the pin stays low until the
     * controller asks for power. */
    const esp_timer_create_args_t args = {
        .callback        = slot_tick,
        .dispatch_method = ESP_TIMER_TASK,  /* callback runs in a task, not an ISR */
        .name            = "heater",
    };
    ESP_RETURN_ON_ERROR(esp_timer_create(&args, &s_timer), TAG, "timer");
    ESP_RETURN_ON_ERROR(esp_timer_start_periodic(s_timer, SLOT_US), TAG, "start");
    return ESP_OK;
}

void heater_set(uint16_t power_pm)
{
    if (power_pm > 1000) {
        power_pm = 1000;
    }
    /* Per mille -> slots, rounded to nearest: 657 pm * 100 slots / 1000
     * = 65.7 -> 66 slots on. (+500 before /1000 is the integer rounding.) */
    s_on_slots = ((uint32_t)power_pm * SLOTS + 500) / 1000;
    s_set_ms   = ms_now();     /* "still alive" timestamp for the stale check */
}
