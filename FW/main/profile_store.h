#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

/* One point of a reflow profile: seconds from the start of the run and the
 * target temperature in centi-degrees, the same unit as sample_store. A
 * profile is always sorted by time; equal times keep their relative order. */
typedef struct {
    int32_t t_s;
    int32_t temp_cc;
} profile_point_t;

/* Up to PROFILE_MAX_COUNT named profiles in NVS. Each has an id, its slot
 * number 0..PROFILE_MAX_COUNT-1, which stays the same until it is deleted.
 * Exactly one is active: the one the page shows and Start runs. There is
 * always at least one profile.
 *
 * Not locked: after profile_store_init(), call these only from the HTTP
 * server task. */

/* Bytes for a name including the terminating 0. Part of the flash format, so
 * changing it makes saved profiles unreadable. */
#define PROFILE_NAME_SIZE   32

/* Read the names from flash, take over a profile saved by firmware that knew
 * only one, and create an empty profile if there is none. NVS must already be
 * initialised (wifi_sta_start does it). */
esp_err_t profile_store_init(void);

int         profile_store_active(void);     /* id, or -1 if init failed */
const char *profile_store_name(int id);     /* NULL if there is no such profile */

esp_err_t profile_store_load(int id, profile_point_t *out, size_t max_points,
                             size_t *count);

/* Replace the points of an existing profile. pts is sorted by time in place
 * before it is written. */
esp_err_t profile_store_save(int id, profile_point_t *pts, size_t count);

/* Commands. Each returns NULL on success or a short reason it was refused,
 * in which case nothing has changed. Names must be unique. */
const char *profile_store_select(int id);
const char *profile_store_create(const char *name, profile_point_t *pts,
                                 size_t count);     /* and make it active */
const char *profile_store_rename(int id, const char *name);
const char *profile_store_delete(int id);
