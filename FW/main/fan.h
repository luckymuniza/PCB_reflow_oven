#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

/* The oven fan: a SUSWE inverter on the RS485 port, Modbus RTU. It is worked
 * by hand from the web page and is independent of the heater controller. */

typedef enum {
    FAN_OFFLINE = 0,    /* the inverter does not answer */
    FAN_STOPPED,
    FAN_RUNNING,
} fan_state_t;

typedef struct {
    fan_state_t state;      /* as reported by the inverter */
    uint16_t    fault;      /* its fault number (manual, chapter 5), 0 = none */
    uint8_t     speed_pct;  /* last speed the inverter accepted since boot */
    int8_t      saved_pct;  /* the same, kept in flash; -1 = none yet */
    bool        vary;       /* the speed swings around speed_pct */
    bool        busy;       /* a command is waiting or being sent */
    const char *error;      /* why the last command failed, NULL = it did not */
} fan_status_t;

/* Open the RS485 port and start the task that talks to the inverter. Needs NVS
 * for the saved speed. */
esp_err_t fan_init(void);

/* Commands, callable from any task. They return at once; the outcome shows up
 * in fan_status(). fan_start() while running changes the speed. With vary the
 * speed swings by +-FAN_VARY_PCT around speed_pct until the next command. */
void fan_start(uint8_t speed_pct, bool vary);
void fan_stop(void);

void fan_status(fan_status_t *out);
