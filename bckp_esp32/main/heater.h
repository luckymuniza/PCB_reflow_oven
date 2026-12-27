#pragma once

#include <stdint.h>
#include "driver/gpio.h"
#include "esp_err.h"

/* Heater output: time-proportioned SSR drive. A 10 ms esp_timer (one mains
 * half-cycle at 50 Hz) steps through a HEATER_PERIOD_MS window and holds the
 * pin high for the first power-fraction of it, so the zero-cross SSR sees
 * whole half-cycles: 1 % resolution with a 1 s window.
 *
 * Not LEDC: on the ESP32, ledc_update_duty() spins with interrupts disabled
 * until the previous update lands at the next PWM period, which at 1 Hz is
 * up to a second and trips the interrupt watchdog.
 *
 * The timer keeps running if the rest of the firmware stalls, so it switches
 * the heater off by itself when heater_set() has not been called for
 * HEATER_STALE_MS. The task watchdog in main.c is the second line. */

/* Drive the pin low and start the switching timer at 0 %. Call first in
 * app_main. */
esp_err_t heater_init(gpio_num_t pin);

/* Set the power in per mille, 0..1000. Must be called at least every
 * HEATER_STALE_MS to keep the heater on. */
void heater_set(uint16_t power_pm);
