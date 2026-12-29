#include "ctrl_params.h"

#include <stdbool.h>
#include <string.h>

#include "nvs.h"

#include "app_config.h"

#define NVS_NAMESPACE   "reflow"
#define NVS_KEY         "ctl1"      /* new key whenever ctrl_params_t changes */

/* app_config.h value -> thousandths of the unit in ctrl_params.h */
#define MILLI(x)    ((int32_t)((x) * 1000.0 + 0.5))

/* The minimum of gain, lead and Ti must stay above 0: they are divisors. */
const ctrl_param_info_t ctrl_param_info[CP_COUNT] = {
    [CP_GAIN]    = { "gain",    MILLI(MODEL_HEAT_GAIN),     100,   20000 },
    [CP_LOSS1]   = { "loss1",   MILLI(MODEL_LOSS_K1 * 1e3),   0,   50000 },
    [CP_LOSS2]   = { "loss2",   MILLI(MODEL_LOSS_K2 * 1e6),   0,  100000 },
    [CP_AMBIENT] = { "ambient", MILLI(MODEL_AMBIENT_C),       0,   60000 },
    [CP_LEAD]    = { "lead",    MILLI(MODEL_LEAD_S),       1000,   60000 },
    [CP_KP]      = { "kp",      MILLI(CTRL_KP * 1e2),         0,   20000 },
    [CP_TI]      = { "ti",      MILLI(CTRL_TI_S),          5000, 1000000 },
};

void ctrl_params_defaults(ctrl_params_t *p)
{
    for (int i = 0; i < CP_COUNT; i++) {
        p->v[i] = ctrl_param_info[i].def;
    }
}

void ctrl_params_load(ctrl_params_t *p)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) == ESP_OK) {
        size_t len = sizeof(*p);
        esp_err_t err = nvs_get_blob(h, NVS_KEY, p, &len);
        nvs_close(h);
        bool ok = (err == ESP_OK && len == sizeof(*p));
        for (int i = 0; ok && i < CP_COUNT; i++) {
            ok = p->v[i] >= ctrl_param_info[i].min &&
                 p->v[i] <= ctrl_param_info[i].max;
        }
        if (ok) {
            return;
        }
    }
    ctrl_params_defaults(p);
}

esp_err_t ctrl_params_save(const ctrl_params_t *p)
{
    ctrl_params_t def;
    ctrl_params_defaults(&def);

    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    if (memcmp(p, &def, sizeof(def)) == 0) {
        err = nvs_erase_key(h, NVS_KEY);
        if (err == ESP_ERR_NVS_NOT_FOUND) {
            err = ESP_OK;
        }
    } else {
        err = nvs_set_blob(h, NVS_KEY, p, sizeof(*p));
    }
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}
