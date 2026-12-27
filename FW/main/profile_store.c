/* Keeps the reflow profiles in flash, so they survive a reboot.
 *
 * NVS ("non-volatile storage") is ESP-IDF's small key-value store in a
 * flash partition, with namespaces as folders. Everything here is in the
 * namespace "reflow":
 *
 *   "p0".."p9"  one profile each, stored as a "blob": the name in a fixed
 *               PROFILE_NAME_SIZE bytes, then the profile_point_t array copied
 *               byte for byte (8 bytes per point). The point count is not
 *               stored; it follows from the blob length.
 *   "active"    slot number of the active profile
 *   "profile"   the only profile of older firmware, points without a name;
 *               moved to "p0" on the first boot
 *
 * Name and points share one blob because NVS replaces an entry atomically: a
 * power cut leaves the old or the new profile, never a mixture. A full
 * profile takes about 350 bytes of the 24 kB partition.
 *
 * Byte-for-byte means the layout of entry_t is the file format: changing it
 * would make saved profiles unreadable. */

#include "profile_store.h"

#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "nvs.h"

#include "app_config.h"

#define NVS_NAMESPACE   "reflow"
#define KEY_ACTIVE      "active"
#define KEY_OLD         "profile"

static const char *TAG = "profiles";

typedef struct {
    char            name[PROFILE_NAME_SIZE];
    profile_point_t pts[PROFILE_MAX_POINTS];
} entry_t;

/* RAM copy of the names; "" = free slot. */
static char s_names[PROFILE_MAX_COUNT][PROFILE_NAME_SIZE];
/* The blob exists but cannot be read. It keeps its slot, so it is never
 * overwritten by accident, but it can only be deleted. */
static bool s_unreadable[PROFILE_MAX_COUNT];
static int  s_active = -1;

static bool exists(int id)
{
    return id >= 0 && id < PROFILE_MAX_COUNT && s_names[id][0] != '\0';
}

static bool usable(int id)
{
    return exists(id) && !s_unreadable[id];
}

static void slot_key(char key[8], int id)
{
    snprintf(key, 8, "p%d", id);
}

/* Stable insertion sort by time: points with equal times keep their order.
 * At most PROFILE_MAX_POINTS entries, so the quadratic cost is irrelevant. */
static void sort_by_time(profile_point_t *pts, size_t count)
{
    for (size_t i = 1; i < count; i++) {
        profile_point_t p = pts[i];
        size_t j = i;
        while (j > 0 && pts[j - 1].t_s > p.t_s) {
            pts[j] = pts[j - 1];
            j--;
        }
        pts[j] = p;
    }
}

/* ---- flash access ---------------------------------------------------- */

static esp_err_t read_entry(nvs_handle_t h, int id, entry_t *e, size_t *count)
{
    char key[8];
    slot_key(key, id);
    /* len goes in as the buffer size and comes back as the bytes read. */
    size_t len = sizeof(*e);
    esp_err_t err = nvs_get_blob(h, key, e, &len);
    if (err != ESP_OK) {
        return err;         /* includes a blob larger than entry_t */
    }
    if (len < sizeof(e->name) ||
        (len - sizeof(e->name)) % sizeof(e->pts[0]) != 0 ||
        e->name[0] == '\0' || e->name[sizeof(e->name) - 1] != '\0') {
        return ESP_ERR_INVALID_SIZE;
    }
    *count = (len - sizeof(e->name)) / sizeof(e->pts[0]);
    return ESP_OK;
}

static esp_err_t write_entry(nvs_handle_t h, int id, const char *name,
                             const profile_point_t *pts, size_t count)
{
    if (count > PROFILE_MAX_POINTS) {
        return ESP_ERR_INVALID_SIZE;
    }
    entry_t e = {0};
    strlcpy(e.name, name, sizeof(e.name));
    if (count > 0) {
        memcpy(e.pts, pts, count * sizeof(*pts));
    }
    char key[8];
    slot_key(key, id);
    return nvs_set_blob(h, key, &e, sizeof(e.name) + count * sizeof(*pts));
}

/* Changes are only guaranteed to be in flash after a commit. */
static esp_err_t commit_close(nvs_handle_t h, esp_err_t err)
{
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "flash write: %s", esp_err_to_name(err));
    }
    return err;
}

/* ---- start-up -------------------------------------------------------- */

/* First boot, or first boot after an update from single-profile firmware. */
static esp_err_t create_first(nvs_handle_t h)
{
    entry_t e;
    size_t len = sizeof(e.pts);
    size_t n   = 0;
    esp_err_t old = nvs_get_blob(h, KEY_OLD, e.pts, &len);
    if (old == ESP_OK && len % sizeof(e.pts[0]) == 0) {
        n = len / sizeof(e.pts[0]);
        sort_by_time(e.pts, n);
    }

    static const char name[] = "Profile 1";
    esp_err_t err = write_entry(h, 0, name, e.pts, n);
    if (err == ESP_OK) {
        strlcpy(s_names[0], name, sizeof(s_names[0]));
        if (n > 0) {
            ESP_LOGI(TAG, "took over the saved profile as \"%s\"", name);
            nvs_erase_key(h, KEY_OLD);  /* harmless if it stays */
        }
    }
    return err;
}

esp_err_t profile_store_init(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }

    bool any = false;
    for (int id = 0; id < PROFILE_MAX_COUNT; id++) {
        entry_t e;
        size_t n;
        esp_err_t r = read_entry(h, id, &e, &n);
        if (r == ESP_ERR_NVS_NOT_FOUND) {
            continue;
        }
        any = true;
        if (r == ESP_OK) {
            strlcpy(s_names[id], e.name, sizeof(s_names[id]));
        } else {
            ESP_LOGE(TAG, "profile in slot %d: %s", id, esp_err_to_name(r));
            snprintf(s_names[id], sizeof(s_names[id]), "(unreadable %d)", id);
            s_unreadable[id] = true;
        }
    }
    if (!any) {
        err = create_first(h);
    }

    uint8_t active = 0;
    nvs_get_u8(h, KEY_ACTIVE, &active);     /* stays 0 if never saved */
    if (usable(active)) {
        s_active = active;
    } else {
        for (int id = 0; id < PROFILE_MAX_COUNT && s_active < 0; id++) {
            if (usable(id)) {
                s_active = id;
            }
        }
    }
    return commit_close(h, err);
}

/* ---- reading --------------------------------------------------------- */

int profile_store_active(void)
{
    return s_active;
}

const char *profile_store_name(int id)
{
    return exists(id) ? s_names[id] : NULL;
}

esp_err_t profile_store_load(int id, profile_point_t *out, size_t max_points,
                             size_t *count)
{
    *count = 0;
    if (!usable(id)) {
        return ESP_ERR_NOT_FOUND;
    }
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READONLY, &h);
    if (err != ESP_OK) {
        return err;
    }
    entry_t e;
    size_t n = 0;
    err = read_entry(h, id, &e, &n);
    nvs_close(h);
    if (err != ESP_OK) {
        return err;
    }
    if (n > max_points) {
        return ESP_ERR_INVALID_SIZE;
    }
    memcpy(out, e.pts, n * sizeof(*out));
    sort_by_time(out, n);
    *count = n;
    return ESP_OK;
}

/* ---- changing -------------------------------------------------------- */

/* Write one profile and, on success, take its name over into RAM. */
static esp_err_t store(int id, const char *name, profile_point_t *pts,
                       size_t count, bool activate)
{
    sort_by_time(pts, count);
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    err = write_entry(h, id, name, pts, count);
    if (err == ESP_OK && activate) {
        err = nvs_set_u8(h, KEY_ACTIVE, (uint8_t)id);
        if (err != ESP_OK) {
            char key[8];
            slot_key(key, id);
            nvs_erase_key(h, key);      /* do not leave half a "create" */
        }
    }
    err = commit_close(h, err);
    if (err == ESP_OK) {
        if (name != s_names[id]) {
            strlcpy(s_names[id], name, sizeof(s_names[id]));
        }
        if (activate) {
            s_active = id;
        }
    }
    return err;
}

/* NULL if the name can be given to profile `self` (-1 = a new one). */
static const char *name_problem(const char *name, int self)
{
    size_t len = strlen(name);
    if (len == 0) {
        return "the name is empty";
    }
    if (len >= PROFILE_NAME_SIZE) {
        return "the name is too long";
    }
    for (size_t i = 0; i < len; i++) {
        if ((unsigned char)name[i] < 0x20) {
            return "the name has invalid characters";
        }
    }
    for (int id = 0; id < PROFILE_MAX_COUNT; id++) {
        if (id != self && exists(id) && strcmp(s_names[id], name) == 0) {
            return "a profile with this name already exists";
        }
    }
    return NULL;
}

esp_err_t profile_store_save(int id, profile_point_t *pts, size_t count)
{
    if (!usable(id)) {
        return ESP_ERR_NOT_FOUND;
    }
    return store(id, s_names[id], pts, count, false);
}

static esp_err_t write_active(int id)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = commit_close(h, nvs_set_u8(h, KEY_ACTIVE, (uint8_t)id));
    }
    if (err == ESP_OK) {
        s_active = id;
    }
    return err;
}

const char *profile_store_select(int id)
{
    if (!exists(id)) {
        return "no such profile";
    }
    if (s_unreadable[id]) {
        return "this profile cannot be read";
    }
    if (id != s_active && write_active(id) != ESP_OK) {
        return "cannot write to flash";
    }
    return NULL;
}

const char *profile_store_create(const char *name, profile_point_t *pts,
                                 size_t count)
{
    const char *problem = name_problem(name, -1);
    if (problem != NULL) {
        return problem;
    }
    int id = 0;
    while (id < PROFILE_MAX_COUNT && exists(id)) {
        id++;
    }
    if (id == PROFILE_MAX_COUNT) {
        return "no free place, delete a profile first";
    }
    return store(id, name, pts, count, true) == ESP_OK
               ? NULL : "cannot write to flash";
}

const char *profile_store_rename(int id, const char *name)
{
    if (!usable(id)) {
        return "no such profile";
    }
    const char *problem = name_problem(name, id);
    if (problem != NULL) {
        return problem;
    }
    profile_point_t pts[PROFILE_MAX_POINTS];
    size_t n = 0;
    if (profile_store_load(id, pts, PROFILE_MAX_POINTS, &n) != ESP_OK) {
        return "cannot read the profile from flash";
    }
    return store(id, name, pts, n, false) == ESP_OK
               ? NULL : "cannot write to flash";
}

const char *profile_store_delete(int id)
{
    if (!exists(id)) {
        return "no such profile";
    }
    if (id == s_active) {
        /* Move to a neighbour first, so the active one always exists. */
        int next = -1;
        for (int i = 0; i < PROFILE_MAX_COUNT; i++) {
            if (i != id && usable(i) && (next < 0 || i < id)) {
                next = i;
            }
        }
        if (next < 0) {
            return "the last profile cannot be deleted";
        }
        if (write_active(next) != ESP_OK) {
            return "cannot write to flash";
        }
    }

    nvs_handle_t h;
    char key[8];
    slot_key(key, id);
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = commit_close(h, nvs_erase_key(h, key));
    }
    if (err != ESP_OK) {
        return "cannot write to flash";
    }
    s_names[id][0]   = '\0';
    s_unreadable[id] = false;
    return NULL;
}
