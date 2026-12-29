#pragma once

#include <stdint.h>
#include "esp_err.h"

/* The controller parameters that can be changed on the page's Settings
 * dialog. The defaults are MODEL_* and CTRL_KP/CTRL_TI_S in app_config.h;
 * saved values live in NVS and win over them. The safety limits are not here
 * on purpose: they change only with a new firmware.
 *
 * Every value is an integer in thousandths of the unit below, which is also
 * the unit on the page and in /api/settings (4100 = 4.1 C/s). */
typedef enum {
    CP_GAIN,        /* C/s at 100 % power */
    CP_LOSS1,       /* 1e-3 / s */
    CP_LOSS2,       /* 1e-6 / (C s) */
    CP_AMBIENT,     /* C */
    CP_LEAD,        /* s */
    CP_KP,          /* % power per C of error */
    CP_TI,          /* s */
    CP_COUNT
} ctrl_param_id_t;

/* Part of the flash format: a changed list needs a new NVS key. */
typedef struct {
    int32_t v[CP_COUNT];
} ctrl_params_t;

typedef struct {
    const char *key;            /* name in /api/settings */
    int32_t     def, min, max;
} ctrl_param_info_t;

extern const ctrl_param_info_t ctrl_param_info[CP_COUNT];

void      ctrl_params_defaults(ctrl_params_t *p);
/* The saved values, or the defaults if there are none or they are not valid.
 * NVS must be initialised. */
void      ctrl_params_load(ctrl_params_t *p);
/* Values equal to the defaults are not stored but removed, so later changes
 * of app_config.h take effect again. */
esp_err_t ctrl_params_save(const ctrl_params_t *p);
