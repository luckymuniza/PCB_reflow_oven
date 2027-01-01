/* Oven controller: decides, once per second, how much heater power to apply.
 *
 * State machine (ctrl_state_t), driven by commands from the web page and by
 * the safety checks:
 *
 *   event              allowed from               goes to
 *   -----------------  -------------------------  --------
 *   start              all but RUNNING, FAULT     RUNNING
 *   manual             all but RUNNING, FAULT     MANUAL
 *   hold               all but RUNNING, FAULT     HOLD
 *   profile time ends  RUNNING                    DONE
 *   safety trip        RUNNING, MANUAL, HOLD      FAULT
 *   stop               any                        IDLE
 *
 * The heater is on only in RUNNING, MANUAL and HOLD. FAULT accepts nothing but
 * Stop, so a trip cannot be overridden by accident.
 *
 * Threading: two tasks touch this module. The sampling loop in main.c calls
 * controller_tick() every second; the HTTP server task calls
 * controller_start/manual/hold/stop/status() whenever a request arrives. Every
 * public function takes s_lock, so all the s_* variables below are only ever
 * read or written by one task at a time. Commands only change the state; the
 * heater power itself is computed and applied in the next tick.
 *
 * Units used throughout:
 *   _cc   centi-degrees C as an integer (12345 = 123.45 C)
 *   _pm   per mille, 0..1000 (1000 = 100 % power)
 *   _ms   milliseconds of device time since boot (esp_timer)
 *   u     power as a float fraction, 0.0..1.0, used only inside the math
 *
 * Time stamps are uint32_t milliseconds, which wrap after ~49.7 days. Every
 * comparison is written as a difference (now - start), which stays correct
 * across the wrap thanks to unsigned arithmetic. */

#include "controller.h"

#include <inttypes.h>
#include <math.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_timer.h"

#include "app_config.h"
#include "heater.h"
#include "profile_store.h"

static const char *TAG = "ctrl";

static SemaphoreHandle_t s_lock;    /* guards every s_* variable below */

static ctrl_state_t s_state = CTRL_IDLE;
static const char  *s_reason;       /* fault text; points at a string literal */
static uint16_t     s_power_pm;     /* power applied on the last tick */
static uint16_t     s_manual_pm;    /* power requested in manual mode */

/* A session is what the page charts: it begins when a profile run starts or
 * manual or constant-temperature mode is entered, and is kept after Stop so a reloaded page can
 * still show the last one. */
static bool     s_session_valid;
static uint32_t s_session_start_ms;
static int32_t  s_hold_cc;      /* the session keeps this temperature, 0 = no */

/* Latest TC1 reading, so a start can check the sensor and anchor the run. */
static int32_t  s_t1_cc;
static bool     s_t1_valid;
static uint32_t s_t1_ms;

/* The run: a copy of the profile taken at start, so editing or saving a new
 * profile cannot change a run in progress. One extra slot for the implicit
 * starting point. A constant temperature is run as a short profile too: a ramp
 * to it, after which sp_at() stays flat. */
static profile_point_t s_prof[PROFILE_MAX_POINTS + 1];
static size_t   s_prof_n;
static uint32_t s_run_start_ms; /* device time the run started */
static uint32_t s_run_ms;       /* time into the run, the profile's x axis */
static uint32_t s_duration_s;   /* time of the last profile point */
static bool     s_sp_valid;     /* s_sp_cc is meaningful (a run is active) */
static int32_t  s_sp_cc;        /* target ("set point") for this tick */
static bool     s_sp_falling;   /* profile is in a cooling segment */
static float    s_integ;        /* PI integral term, as a power fraction */
static uint32_t s_prev_ms;      /* time of the previous run_step, for dt */

/* Parameters as set (thousandths, see ctrl_params.h), and converted to the
 * units the math uses. Changed only by controller_set_params(). */
static ctrl_params_t s_params;
static float    s_gain;         /* C/s at 100 % power */
static float    s_loss1;        /* 1/s */
static float    s_loss2;        /* 1/(C s) */
static float    s_ambient;      /* C */
static uint32_t s_lead_ms;      /* feed-forward look-ahead */
static float    s_kp;           /* power fraction per C of error */
static float    s_ti;           /* integral time, s */

/* Safety bookkeeping.
 *
 * No-rise check: s_hi_* remember when power first went >= 95 % and what TC1
 * read at that moment.
 *
 * Falling check: s_hist is a small ring of the last CTRL_FALLING_WINDOW_S
 * TC1 readings (one per tick, so one per second). s_hist_i is the slot to
 * write next, s_hist_n how many slots are filled (stops growing when full). */
static bool     s_hi_active;
static uint32_t s_hi_start_ms;
static int32_t  s_hi_start_cc;
static int32_t  s_hist[CTRL_FALLING_WINDOW_S];
static size_t   s_hist_n;
static size_t   s_hist_i;

static uint32_t now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

static void reset_safety(void)
{
    s_hi_active = false;
    s_hist_n = 0;
    s_hist_i = 0;
}

/* Target at a time into the run: linear between points, flat past the end.
 *
 * Example with points (0 s, 25 C) and (100 s, 150 C), asked for 40 s:
 *   c0 + (c1 - c0) * (t - t0) / (t1 - t0)
 *   = 2500 + (15000 - 2500) * (40000 - 0) / (100000 - 0) = 7500  -> 75.00 C
 * The multiplication is done in int64_t before the division, so nothing is
 * lost to integer rounding until the very end, and nothing overflows. */
static int32_t sp_at(uint32_t run_ms)
{
    if (run_ms <= (uint32_t)s_prof[0].t_s * 1000u) {
        return s_prof[0].temp_cc;
    }
    for (size_t i = 1; i < s_prof_n; i++) {
        int64_t t0 = (int64_t)s_prof[i - 1].t_s * 1000;
        int64_t t1 = (int64_t)s_prof[i].t_s * 1000;
        /* run_ms > t0 here, so equal times (t1 == t0) never divide. */
        if ((int64_t)run_ms <= t1) {
            int64_t c0 = s_prof[i - 1].temp_cc;
            int64_t c1 = s_prof[i].temp_cc;
            return (int32_t)(c0 + (c1 - c0) * ((int64_t)run_ms - t0) / (t1 - t0));
        }
    }
    return s_prof[s_prof_n - 1].temp_cc;
}

/* One control step of a profile run or constant temperature. Returns the power fraction 0..1.
 *
 *   u = u_ff + Kp * err + integ
 *
 * u_ff  feed-forward: what the oven model says is needed to follow the
 *       profile. Does most of the work, so the PI part only corrects for
 *       model error (door opened, different load, ...).
 * Kp*err  proportional: react to the current error. With Kp = 0.025,
 *       being 10 C below target adds 25 % power.
 * integ  integral: slowly accumulates a persistent error, so a steady
 *       offset the model gets wrong is eventually removed.
 *
 * Feed-forward worked example (default parameters): heading for 150 C
 * and rising 0.5 C/s,
 *   d    = 150 - 20                          = 130 C above ambient
 *   loss = 0.0021*130 + 0.0000064*130^2      = 0.27 + 0.11 = 0.38 C/s
 *   u_ff = (slope + loss) / gain = (0.5 + 0.38) / 4.1   = 0.21  -> 21 %
 * Holding at 150 C instead (slope 0) needs 0.38 / 4.1 = 9 %. */
static float run_step(uint32_t now, int32_t t1_cc, bool t1_valid)
{
    s_sp_cc = sp_at(s_run_ms);
    s_sp_valid = true;
    if (!t1_valid) {
        return 0.0f;    /* safety_check() faults this tick */
    }

    /* Feed-forward: the power the model needs to follow the profile's slope
     * over the look-ahead time, at the temperature it is heading for.
     * Looking ahead compensates for the elements' lag. */
    int32_t sp_lead = sp_at(s_run_ms + s_lead_ms);
    /* Average profile slope over the look-ahead, in C/s (/100: cc -> C). */
    float slope = (float)(sp_lead - s_sp_cc) / 100.0f / ((float)s_lead_ms / 1000.0f);
    /* Heat loss depends on how far above room temperature the oven is. */
    float d = (float)sp_lead / 100.0f - s_ambient;
    if (d < 0.0f) {
        d = 0.0f;
    }
    float loss = s_loss1 * d + s_loss2 * d * d;
    float u_ff = (slope + loss) / s_gain;

    /* A cooling segment steeper than the model's natural cooling gives a
     * negative feed-forward. The heater cannot cool, and left negative it
     * cancels the PI correction: with the door open and the oven below
     * target, the heater stayed off until it was ~15 C behind. */
    if (u_ff < 0.0f) {
        u_ff = 0.0f;
    }
    if (u_ff > 1.0f) {
        u_ff = 1.0f;
    }

    /* Whether the profile asks for falling temperature right now. */
    s_sp_falling = sp_at(s_run_ms + 1000u) < s_sp_cc;

    /* Error in C: positive = oven is colder than it should be. */
    float err = (float)(s_sp_cc - t1_cc) / 100.0f;
    /* Seconds since the last step; normally 1.0, but measured rather than
     * assumed so a late tick still integrates the right amount. */
    float dt  = (float)(now - s_prev_ms) / 1000.0f;
    s_prev_ms = now;

    float u = u_ff + s_kp * err + s_integ;

    /* Conditional integration: no winding up while the output is already
     * saturated in the direction the error pushes.
     *
     * Without this, "integral windup": during a fast ramp the heater is at
     * 100 % and still behind, the integral keeps growing, and when the oven
     * finally catches up that stored-up integral holds the power high and
     * overshoots the peak - exactly the wrong place for a reflow profile.
     *
     * Integration rate: a constant error of 5 C adds Kp*5 = 12.5 % power every
     * Ti (80 s by default). */
    if (!((u >= 1.0f && err > 0.0f) || (u <= 0.0f && err < 0.0f))) {
        s_integ += s_kp * err * dt / s_ti;
    }

    /* The heater can only deliver 0..100 %, whatever the math asks for. */

    if (u < 0.0f) {
        u = 0.0f;
    }
    if (u > 1.0f) {
        u = 1.0f;
    }
    return u;
}

/* Returns a fault reason, or NULL when everything is in order.
 *
 * Called every tick while the heater may be on (RUNNING, MANUAL or HOLD), with the
 * power u that is about to be applied. The checks, cheapest and most serious
 * first:
 *   1. TC1 unreadable          - we are blind, so never heat.
 *   2. TC1 at/above the cutoff - absolute over-temperature limit.
 *   3. no rise at full power   - probe outside the oven, or heater dead.
 *   4. far below target and still falling (not in manual) - heater not heating
 *      while the profile wants heat.
 * Returning a reason makes controller_tick() latch FAULT and force 0 power. */
static const char *safety_check(uint32_t now, int32_t t1_cc, bool t1_valid, float u)
{
    if (!t1_valid) {
        return "TC1 fault";
    }
    if (t1_cc >= CTRL_SAFETY_MAX_C * 100) {
        return "over-temperature cutoff";
    }

    /* Near full power for a whole window must produce some rise; if not, the
     * probe is probably out of the oven or the heater is not heating.
     *
     * Timeline: power reaches 95 % -> remember (time, temp). Each time a full
     * CTRL_NORISE_WINDOW_S has passed, compare: risen enough -> start a new
     * window from here; not enough -> trip. Power dropping below 95 % at any
     * moment cancels the window, and the next one starts from scratch. */
    if (u >= 0.95f) {
        if (!s_hi_active) {
            s_hi_active   = true;
            s_hi_start_ms = now;
            s_hi_start_cc = t1_cc;
        } else if (now - s_hi_start_ms >= CTRL_NORISE_WINDOW_S * 1000u) {
            if (t1_cc - s_hi_start_cc < CTRL_NORISE_MIN_C * 100) {
                return "no temperature rise at full power";
            }
            s_hi_start_ms = now;
            s_hi_start_cc = t1_cc;
        }
    } else {
        s_hi_active = false;
    }

    /* Ring of the last CTRL_FALLING_WINDOW_S readings; once full, the slot
     * about to be overwritten is the oldest. */
    bool    full   = (s_hist_n == CTRL_FALLING_WINDOW_S);
    int32_t oldest = s_hist[s_hist_i];
    s_hist[s_hist_i] = t1_cc;
    s_hist_i = (s_hist_i + 1) % CTRL_FALLING_WINDOW_S;
    if (!full) {
        s_hist_n++;
    }
    /* Detects a heater that is not heating, so it only applies while the
     * profile rises or holds. In a cooling segment being below target is
     * harmless and is what opening the door does.
     *
     * All four must hold: a target (not manual), CTRL_FALLING_WINDOW_S of
     * history, more than CTRL_DEVIATION_C below target, and colder now than
     * CTRL_FALLING_WINDOW_S seconds ago. The last one keeps a slow but
     * recovering oven from tripping: being behind is fine while it climbs. */
    if (s_state != CTRL_MANUAL && full && !s_sp_falling &&
        s_sp_cc - t1_cc > CTRL_DEVIATION_C * 100 && t1_cc < oldest) {
        return "far below target and falling";
    }
    return NULL;
}

/* Snapshot of the state for callers outside the lock. Caller holds s_lock. */
static void fill_status(ctrl_status_t *out)
{
    *out = (ctrl_status_t){
        .state        = s_state,
        .reason       = (s_state == CTRL_FAULT) ? s_reason : NULL,
        .power_pm     = s_power_pm,
        .sp_valid     = s_sp_valid,
        .sp_cc        = s_sp_cc,
        .session_valid    = s_session_valid,
        .session_start_ms = s_session_start_ms,
        .hold_cc      = s_hold_cc,
        .run_s        = s_run_ms / 1000,
        .duration_s   = s_duration_s,
    };
}

void controller_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    configASSERT(s_lock != NULL);
    ctrl_params_t p;
    ctrl_params_defaults(&p);
    controller_set_params(&p);
    heater_set(0);
}

const char *controller_set_params(const ctrl_params_t *p)
{
    const char *refused = NULL;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_state == CTRL_RUNNING || s_state == CTRL_HOLD) {
        refused = "the controller is heating, press Stop before changing its settings";
    } else {
        s_params  = *p;
        s_gain    = (float)p->v[CP_GAIN] / 1e3f;
        s_loss1   = (float)p->v[CP_LOSS1] / 1e6f;
        s_loss2   = (float)p->v[CP_LOSS2] / 1e9f;
        s_ambient = (float)p->v[CP_AMBIENT] / 1e3f;
        s_lead_ms = (uint32_t)p->v[CP_LEAD];
        s_kp      = (float)p->v[CP_KP] / 1e5f;      /* % -> fraction */
        s_ti      = (float)p->v[CP_TI] / 1e3f;
    }
    xSemaphoreGive(s_lock);
    return refused;
}

void controller_get_params(ctrl_params_t *out)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_params;
    xSemaphoreGive(s_lock);
}

/* The heart of the controller, called once a second from main.c:
 *   1. remember the TC1 reading (controller_start needs it)
 *   2. work out the power the current state asks for
 *   3. run the safety checks, which can override it to 0 and latch FAULT
 *   4. send the power to heater.c - every tick, even when it is 0, because
 *      heater.c switches off by itself if it is not refreshed for 3 s
 *   5. report the status back for the console and the sample store */
void controller_tick(uint32_t now, int32_t t1_cc, bool t1_valid,
                     ctrl_status_t *out)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);

    s_t1_cc    = t1_cc;
    s_t1_valid = t1_valid;
    s_t1_ms    = now;

    float u = 0.0f;
    s_sp_valid = false;

    if (s_state == CTRL_RUNNING) {
        s_run_ms = now - s_run_start_ms;
        if (s_run_ms >= s_duration_s * 1000u) {
            s_run_ms = s_duration_s * 1000u;
            s_state  = CTRL_DONE;
            ESP_LOGI(TAG, "profile finished");
        } else {
            u = run_step(now, t1_cc, t1_valid);
        }
    } else if (s_state == CTRL_HOLD) {
        s_run_ms = now - s_run_start_ms;
        u = run_step(now, t1_cc, t1_valid);
    } else if (s_state == CTRL_MANUAL) {
        u = (float)s_manual_pm / 1000.0f;
    }

    if (s_state == CTRL_RUNNING || s_state == CTRL_MANUAL || s_state == CTRL_HOLD) {
        const char *why = safety_check(now, t1_cc, t1_valid, u);
        if (why != NULL) {
            s_state  = CTRL_FAULT;
            s_reason = why;
            u = 0.0f;
            ESP_LOGE(TAG, "FAULT: %s, heater off", why);
        }
    }

    /* Fraction -> per mille, rounded (0.6565 -> 657). In IDLE, DONE and
     * FAULT u is still 0 here, so the heater gets an explicit off. */
    s_power_pm = (uint16_t)lroundf(u * 1000.0f);
    heater_set(s_power_pm);
    fill_status(out);

    xSemaphoreGive(s_lock);
}

/* NULL if the last TC1 reading is good and recent. Caller holds s_lock. */
static const char *t1_problem(uint32_t now)
{
    /* Last reading bad, or none for 3 s (sampling loop not ticking). */
    return (!s_t1_valid || now - s_t1_ms > 3000) ? "TC1 is not reading" : NULL;
}

/* Called from the HTTP task on "Start". The checks that only need the
 * profile run first, outside the lock (flash reads are slow and must not
 * hold up controller_tick). Then, under the lock, the checks that need the
 * current state, and finally the run is set up. Heating starts on the next
 * tick, at most a second later. */
const char *controller_start(void)
{
    profile_point_t pts[PROFILE_MAX_POINTS];
    size_t n = 0;
    if (profile_store_load(profile_store_active(), pts,
                           PROFILE_MAX_POINTS, &n) != ESP_OK) {
        return "cannot read the profile from flash";
    }
    if (n == 0) {
        return "the profile is empty";
    }
    if (pts[n - 1].t_s <= 0) {
        return "profile has no duration";
    }
    for (size_t i = 0; i < n; i++) {
        if (pts[i].temp_cc > (CTRL_SAFETY_MAX_C - CTRL_SAFETY_MARGIN_C) * 100) {
            return "profile is too close to the safety cutoff";
        }
    }

    const char *refused = NULL;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    uint32_t now = now_ms();
    if (s_state == CTRL_RUNNING) {
        refused = "already running";
    } else if (s_state == CTRL_FAULT) {
        refused = "clear the fault with Stop first";
    } else if ((refused = t1_problem(now)) == NULL) {
        /* A profile that does not start at 0 s ramps from the oven's
         * temperature now, rather than jumping to its first point. */
        size_t k = 0;
        if (pts[0].t_s > 0) {
            s_prof[k++] = (profile_point_t){ .t_s = 0, .temp_cc = s_t1_cc };
        }
        for (size_t i = 0; i < n; i++) {
            s_prof[k++] = pts[i];
        }
        /* Fresh run: clear everything a previous run may have left. */
        s_prof_n       = k;
        s_duration_s   = (uint32_t)pts[n - 1].t_s;
        s_run_start_ms = now;
        s_run_ms       = 0;
        s_session_valid    = true;
        s_session_start_ms = now;
        s_hold_cc      = 0;
        s_integ        = 0.0f;
        s_sp_falling   = false;
        s_prev_ms      = now;
        s_reason       = NULL;
        s_state        = CTRL_RUNNING;
        reset_safety();
        ESP_LOGI(TAG, "profile started, %u points, %" PRIu32 " s",
                 (unsigned)n, s_duration_s);
    }
    xSemaphoreGive(s_lock);
    return refused;
}

const char *controller_manual(uint16_t power_pm)
{
    const char *refused = NULL;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_state == CTRL_RUNNING) {
        refused = "stop the profile run first";
    } else if (s_state == CTRL_FAULT) {
        refused = "clear the fault with Stop first";
    } else {
        /* Entering manual starts a new session; changing the power while
         * already in manual does not. */
        if (s_state != CTRL_MANUAL) {
            reset_safety();
            s_session_valid    = true;      /* changing power keeps the session */
            s_session_start_ms = now_ms();
            s_hold_cc          = 0;
        }
        s_manual_pm = (power_pm > 1000) ? 1000 : power_pm;
        s_state     = CTRL_MANUAL;
        ESP_LOGI(TAG, "manual power %u.%u %%", s_manual_pm / 10, s_manual_pm % 10);
    }
    xSemaphoreGive(s_lock);
    return refused;
}

/* The target ramps up from the oven's temperature rather than jumping, so the
 * controller does not overshoot; to a lower temperature it jumps, as only
 * waiting helps there. */
const char *controller_hold(int32_t temp_cc)
{
    if (temp_cc <= 0) {
        return "the temperature is too low";
    }
    if (temp_cc > (CTRL_SAFETY_MAX_C - CTRL_SAFETY_MARGIN_C) * 100) {
        return "the temperature is too close to the safety cutoff";
    }

    const char *refused = NULL;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    uint32_t now = now_ms();
    if (s_state == CTRL_RUNNING) {
        refused = "stop the profile run first";
    } else if (s_state == CTRL_FAULT) {
        refused = "clear the fault with Stop first";
    } else if ((refused = t1_problem(now)) == NULL) {
        s_prof_n = 0;
        int32_t rise = temp_cc - s_t1_cc;
        if (rise > 0) {
            s_prof[s_prof_n++] = (profile_point_t){ .t_s = 0, .temp_cc = s_t1_cc };
        }
        s_prof[s_prof_n++] = (profile_point_t){
            .t_s     = (rise > 0) ? (rise + HOLD_RAMP_CC_S - 1) / HOLD_RAMP_CC_S : 0,
            .temp_cc = temp_cc,
        };
        s_duration_s   = 0;
        s_run_start_ms = now;
        s_run_ms       = 0;
        /* A new temperature while one is kept continues the session, and the
         * integral term, which holds what the model gets wrong. */
        if (s_state != CTRL_HOLD) {
            s_session_valid    = true;
            s_session_start_ms = now;
            s_integ        = 0.0f;
            s_sp_falling   = false;
            s_prev_ms      = now;
            s_reason       = NULL;
            reset_safety();
        }
        s_hold_cc = temp_cc;
        s_state   = CTRL_HOLD;
        ESP_LOGI(TAG, "constant temperature %" PRId32 " C", temp_cc / 100);
    }
    xSemaphoreGive(s_lock);
    return refused;
}

/* Always accepted. Switches the heater off immediately rather than waiting
 * for the next tick. The session is kept, so the chart still shows it. */
void controller_stop(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_state     = CTRL_IDLE;
    s_reason    = NULL;
    s_sp_valid  = false;
    s_power_pm  = 0;
    heater_set(0);
    xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "stopped, heater off");
}

void controller_status(ctrl_status_t *out)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    fill_status(out);
    xSemaphoreGive(s_lock);
}

const char *controller_state_name(ctrl_state_t s)
{
    switch (s) {
    case CTRL_IDLE:    return "idle";
    case CTRL_MANUAL:  return "manual";
    case CTRL_RUNNING: return "running";
    case CTRL_HOLD:    return "hold";
    case CTRL_DONE:    return "done";
    case CTRL_FAULT:   return "fault";
    }
    return "?";
}
