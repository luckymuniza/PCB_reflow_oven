#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "ctrl_params.h"

/* Oven controller. Runs the saved profile against TC1, keeps a
 * constant temperature, or holds a fixed manual power, and applies the safety cutoffs in all. All work happens in
 * controller_tick(), called once per sample by the sampling loop; the HTTP
 * layer only sends commands and reads status. */

typedef enum {
    CTRL_IDLE,      /* heater off */
    CTRL_MANUAL,    /* fixed power set from the page */
    CTRL_RUNNING,   /* following the profile */
    CTRL_HOLD,      /* keeping a constant temperature until Stop */
    CTRL_DONE,      /* profile finished, heater off */
    CTRL_FAULT,     /* safety trip, heater off; latched until Stop */
} ctrl_state_t;

typedef struct {
    ctrl_state_t state;
    const char  *reason;        /* fault text, NULL unless CTRL_FAULT */
    uint16_t     power_pm;      /* heater power applied, per mille */
    bool         sp_valid;      /* a profile or constant temperature gives a target */
    int32_t      sp_cc;         /* target temperature, centi-degrees */
    bool         session_valid;     /* a run or manual session has started */
    uint32_t     session_start_ms;  /* device time it started; the page's time 0 */
    int32_t      hold_cc;       /* constant temperature of the session, also
                                   after Stop; 0 = another kind of session */
    uint32_t     run_s;         /* seconds into the run */
    uint32_t     duration_s;    /* time of the last profile point, 0 in CTRL_HOLD */
} ctrl_status_t;

/* Starts with the default parameters. */
void controller_init(void);

/* Model and PI parameters. Refused (returns the reason) while a profile runs or
 * a temperature is kept, so that one run is never controlled by two sets. */
const char *controller_set_params(const ctrl_params_t *p);
void        controller_get_params(ctrl_params_t *out);

/* Feed one TC1 reading; computes and applies the heater power, and reports
 * the resulting status for logging. now_ms is device time (esp_timer). */
void controller_tick(uint32_t now_ms, int32_t t1_cc, bool t1_valid,
                     ctrl_status_t *out);

/* Commands. Each returns NULL on success or a short reason it was refused. */
const char *controller_start(void);             /* run the active profile */
const char *controller_manual(uint16_t power_pm);
/* Heat to this temperature and keep it until Stop. Called again, it changes the
 * temperature. */
const char *controller_hold(int32_t temp_cc);
void        controller_stop(void);              /* heater off, clears a fault */

void        controller_status(ctrl_status_t *out);
const char *controller_state_name(ctrl_state_t s);
