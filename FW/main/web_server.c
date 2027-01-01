/* HTTP server: serves the page and a small JSON/text API.
 *
 *   GET  /                  index.html (compiled into the firmware)
 *   GET  /api/samples?since=N   new samples + controller status (polled)
 *   GET  /api/profile       active profile, list of all, and the limits
 *   POST /api/profile?id=N  save the points of profile N to flash
 *   POST /api/profiles?cmd= select&id=N | new | rename&id=N | delete&id=N
 *   POST /api/control?cmd=  start&id=N | stop | manual&power=N | hold&temp=N
 *   GET  /api/settings      controller parameters with defaults and limits
 *   POST /api/settings      change and save them
 *   POST /api/fan?cmd=      start&speed=N[&vary=1] | stop
 *
 * esp_http_server runs all handlers in its one server task, one request at
 * a time. Handlers talk to the rest of the firmware only through
 * sample_store, profile_store and the controller_* and fan_* commands, all
 * of which are safe to call from another task. */

#include "web_server.h"

#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_http_server.h"
#include "esp_log.h"

#include "app_config.h"
#include "controller.h"
#include "fan.h"
#include "profile_store.h"
#include "sample_store.h"

static const char *TAG = "web";

/* Upper bound on samples returned by one request. A client that is further
 * behind than this simply issues another request; the response tells it where
 * it got to. Keeps response time and socket buffer use bounded. */
#define MAX_PER_REQUEST     600
#define FETCH_BATCH         64

static const char *s_chip_name = "?";
static uint32_t    s_period_ms = 1000;

/* index.html is linked into the binary by EMBED_FILES in CMakeLists.txt. */
extern const uint8_t index_html_start[] asm("_binary_index_html_start");
extern const uint8_t index_html_end[]   asm("_binary_index_html_end");

/* ---- buffered chunk emitter ------------------------------------------
 * Accumulates formatted output and flushes in large pieces. Sending one HTTP
 * chunk per sample would work but wastes a few bytes of framing and a syscall
 * on every value. */
typedef struct {
    httpd_req_t *req;
    char         buf[1024];
    size_t       len;
    esp_err_t    err;
} emitter_t;

static void emit_flush(emitter_t *e)
{
    if (e->err != ESP_OK || e->len == 0) {
        return;
    }
    e->err = httpd_resp_send_chunk(e->req, e->buf, e->len);
    e->len = 0;
}

/* printf into the buffer. Once an error is recorded in e->err every later
 * call does nothing, so a handler can emit() many times and check for
 * failure only once at the end. */
static void emit(emitter_t *e, const char *fmt, ...)
{
    if (e->err != ESP_OK) {
        return;
    }
    for (int attempt = 0; attempt < 2; attempt++) {
        va_list ap;
        va_start(ap, fmt);
        int n = vsnprintf(e->buf + e->len, sizeof(e->buf) - e->len, fmt, ap);
        va_end(ap);

        if (n < 0) {
            e->err = ESP_FAIL;
            return;
        }
        if ((size_t)n < sizeof(e->buf) - e->len) {
            e->len += (size_t)n;
            return;
        }
        /* Did not fit: flush and try once more into an empty buffer. */
        emit_flush(e);
        if (e->err != ESP_OK) {
            return;
        }
    }
    e->err = ESP_FAIL;   /* single item larger than the whole buffer */
}

/* ---- handlers -------------------------------------------------------- */

static esp_err_t index_get(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, (const char *)index_html_start,
                           index_html_end - index_html_start);
}

/* GET /api/samples?since=N - the page calls this about once a second.
 *
 * Example response (formatted; the real one is a single line):
 *   {"head":5000, "first":4998, "period_ms":1000, "chip":"MAX31856",
 *    "tc":[{"cj":2531,"open":0,"ovuv":0},
 *          {"cj":null,"open":0,"ovuv":0,"error":"no response"}],
 *    "ctl":{"state":"running","power":657,"run_s":95,"duration_s":300,
 *           "session_start_ms":120000},
 *    "fan":{"state":"running","speed":60,"vary":10,"saved":60,"fault":0,
 *           "busy":false},
 *    "samples":[[214000,14825,14600,15000,657],
 *               [215000,14900,null,15050,640]],
 *    "next":5000}
 *
 * That was a request with since=4998: two samples (4998, 4999) were new.
 * The page sends since=5000 next time. Each row is
 * [t_ms, T1, T2, target, power]; 14825 = 148.25 C, 657 = 65.7 %.
 *
 * The response is sent in chunks as it is built (HTTP chunked transfer
 * encoding), so its total size need not be known in advance and it never
 * has to fit in RAM at once. */
static esp_err_t samples_get(httpd_req_t *req)
{
    uint32_t since = 0;
    char query[64];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        char val[16];
        if (httpd_query_key_value(query, "since", val, sizeof(val)) == ESP_OK) {
            since = (uint32_t)strtoul(val, NULL, 10);
        }
    }

    const uint32_t head = sample_store_head();

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");

    /* Samples are copied out FETCH_BATCH at a time onto the stack (64 x
     * 24 bytes = 1.5 kB), rather than all 600 at once (14 kB), which would
     * not fit in this task's 6 kB stack.
     * The store holds its lock only during each copy, never while sending. */
    sample_t batch[FETCH_BATCH];
    uint32_t first = since;     /* may be moved forward if since is too old */
    size_t   got   = sample_store_fetch(since, batch, FETCH_BATCH, &first);

    ctrl_status_t cs;
    controller_status(&cs);

    emitter_t e = { .req = req, .len = 0, .err = ESP_OK };
    emit(&e, "{\"head\":%" PRIu32 ",\"first\":%" PRIu32
             ",\"period_ms\":%" PRIu32 ",\"chip\":\"%s\"",
         head, first, s_period_ms, s_chip_name);

    /* Latest converter state for TC1 and TC2: cold junction in centi-degrees
     * (null when unusable) and the fault flags. */
    sensor_info_t tc[2];
    sample_store_get_sensors(tc);
    for (int i = 0; i < 2; i++) {
        emit(&e, "%s{\"cj\":", (i == 0) ? ",\"tc\":[" : ",");
        if (tc[i].vcj) {
            emit(&e, "%" PRId32, tc[i].cj_cc);
        } else {
            emit(&e, "null");
        }
        emit(&e, ",\"open\":%d,\"ovuv\":%d", tc[i].open, tc[i].ovuv);
        if (tc[i].error != NULL) {
            emit(&e, ",\"error\":\"%s\"", tc[i].error);
        }
        emit(&e, "}");
    }
    emit(&e, "]");

    /* Controller state. session_start_ms is device time on the same clock as
     * the samples: the page charts only samples from then on, with it as
     * time 0, so a profile run lines up with its profile. */
    emit(&e, ",\"ctl\":{\"state\":\"%s\",\"power\":%u,\"run_s\":%" PRIu32
             ",\"duration_s\":%" PRIu32,
         controller_state_name(cs.state), (unsigned)cs.power_pm,
         cs.run_s, cs.duration_s);
    if (cs.reason != NULL) {
        emit(&e, ",\"reason\":\"%s\"", cs.reason);
    }
    /* Only for a session at constant temperature, also after Stop. */
    if (cs.hold_cc != 0) {
        emit(&e, ",\"hold\":%" PRId32, cs.hold_cc);
    }
    if (cs.session_valid) {
        emit(&e, ",\"session_start_ms\":%" PRIu32, cs.session_start_ms);
    }
    emit(&e, "}");

    /* Fan inverter: its own state, and the outcome of the last command. */
    static const char *const fan_names[] = {
        [FAN_OFFLINE] = "offline", [FAN_STOPPED] = "stopped", [FAN_RUNNING] = "running",
    };
    fan_status_t fs;
    fan_status(&fs);
    emit(&e, ",\"fan\":{\"state\":\"%s\",\"speed\":%u,\"vary\":%d,\"fault\":%u,\"busy\":%s",
         fan_names[fs.state], (unsigned)fs.speed_pct,
         fs.vary ? FAN_VARY_PCT : 0, (unsigned)fs.fault,
         fs.busy ? "true" : "false");
    if (fs.saved_pct >= 0) {
        emit(&e, ",\"saved\":%d", fs.saved_pct);
    }
    if (fs.error != NULL) {
        emit(&e, ",\"error\":\"%s\"", fs.error);
    }
    emit(&e, "},\"samples\":[");

    size_t   budget = MAX_PER_REQUEST;
    uint32_t idx    = first;
    size_t   sent   = 0;

    while (got > 0 && budget > 0 && e.err == ESP_OK) {
        for (size_t i = 0; i < got && budget > 0; i++, budget--, sent++) {
            const sample_t *s = &batch[i];
            /* Row: [t_ms, T1, T2, target, power per mille]. Temperatures go
             * out as integer centi-degrees, or null when the channel was
             * faulted (or, for the target, no run was active); the page
             * divides by 100. */
            if (s->v1) {
                emit(&e, "%s[%" PRIu32 ",%" PRId32,
                     (sent ? "," : ""), s->t_ms, s->t1_cc);
            } else {
                emit(&e, "%s[%" PRIu32 ",null", (sent ? "," : ""), s->t_ms);
            }
            if (s->v2) {
                emit(&e, ",%" PRId32, s->t2_cc);
            } else {
                emit(&e, ",null");
            }
            if (s->vsp) {
                emit(&e, ",%" PRId32 ",%u]", s->sp_cc, (unsigned)s->power_pm);
            } else {
                emit(&e, ",null,%u]", (unsigned)s->power_pm);
            }
        }
        idx += got;
        if (budget == 0) {
            break;
        }
        got = sample_store_fetch(idx, batch, FETCH_BATCH, NULL);
    }

    /* The client's new cursor: just past the last sample sent. If this is
     * still below head, the page knows there is more and asks again. */
    emit(&e, "],\"next\":%" PRIu32 "}", first + (uint32_t)sent);
    emit_flush(&e);

    if (e.err != ESP_OK) {
        return e.err;
    }
    return httpd_resp_send_chunk(req, NULL, 0);   /* end of response */
}

/* Value of ?id= in the URL, or -1. */
static int query_id(httpd_req_t *req)
{
    char query[64];
    char val[8];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
        httpd_query_key_value(query, "id", val, sizeof(val)) != ESP_OK) {
        return -1;
    }
    char *end;
    long id = strtol(val, &end, 10);
    return (val[0] != '\0' && *end == '\0' && id >= 0 && id < PROFILE_MAX_COUNT)
               ? (int)id : -1;
}

static esp_err_t send_refused(httpd_req_t *req, const char *reason)
{
    httpd_resp_set_type(req, "text/plain");
    httpd_resp_set_status(req, "409 Conflict");
    return httpd_resp_sendstr(req, reason);
}

/* A JSON string. Names never contain control characters (profile_store
 * refuses them), so only the quote and the backslash need escaping. */
static void emit_json_str(emitter_t *e, const char *s)
{
    emit(e, "\"");
    for (; *s != '\0'; s++) {
        emit(e, (*s == '"' || *s == '\\') ? "\\%c" : "%c", *s);
    }
    emit(e, "\"");
}

/* The answer to GET /api/profile and to every successful /api/profiles
 * command: the active profile's points, the list of all profiles, and the
 * limits the firmware enforces, so the page validates against the same
 * numbers. Temperatures are centi-degrees, as in /api/samples.
 *
 *   {"max_points":32, ..., "max_profiles":20, "name_max":31, "active":0,
 *    "profiles":[{"id":0,"name":"Profile 1"}], "points":[[0,2500],[90,15000]]}
 */
static esp_err_t send_profiles(httpd_req_t *req)
{
    profile_point_t pts[PROFILE_MAX_POINTS];
    size_t n = 0;
    int active = profile_store_active();
    esp_err_t err = profile_store_load(active, pts, PROFILE_MAX_POINTS, &n);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "profile load: %s", esp_err_to_name(err));
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                            "cannot read the profile from flash");
        return ESP_FAIL;
    }

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");

    emitter_t e = { .req = req, .len = 0, .err = ESP_OK };
    emit(&e, "{\"max_points\":%d,\"temp_min_cc\":%d,\"temp_max_cc\":%d,"
             "\"max_time_s\":%d,\"max_profiles\":%d,\"name_max\":%d,"
             "\"active\":%d,\"profiles\":[",
         PROFILE_MAX_POINTS, PROFILE_TEMP_MIN_C * 100, PROFILE_TEMP_MAX_C * 100,
         PROFILE_MAX_TIME_S, PROFILE_MAX_COUNT, PROFILE_NAME_SIZE - 1, active);
    const char *sep = "";
    for (int id = 0; id < PROFILE_MAX_COUNT; id++) {
        const char *name = profile_store_name(id);
        if (name != NULL) {
            emit(&e, "%s{\"id\":%d,\"name\":", sep, id);
            emit_json_str(&e, name);
            emit(&e, "}");
            sep = ",";
        }
    }
    emit(&e, "],\"points\":[");
    for (size_t i = 0; i < n; i++) {
        emit(&e, "%s[%" PRId32 ",%" PRId32 "]",
             (i ? "," : ""), pts[i].t_s, pts[i].temp_cc);
    }
    emit(&e, "]}");
    emit_flush(&e);

    if (e.err != ESP_OK) {
        return e.err;
    }
    return httpd_resp_send_chunk(req, NULL, 0);
}

static esp_err_t profile_get(httpd_req_t *req)
{
    return send_profiles(req);
}

/* Body format for POST /api/profile: one point per line, "t_s,temp_cc", both
 * integers. An empty body is a valid empty profile. Plain text rather than
 * JSON keeps the parser to a few lines of strtol. */
static bool parse_profile(const char *p, profile_point_t *out, size_t *count)
{
    size_t n = 0;
    for (;;) {
        while (*p == '\n' || *p == '\r' || *p == ' ') {
            p++;
        }
        if (*p == '\0') {
            break;
        }
        if (n == PROFILE_MAX_POINTS) {
            return false;
        }

        char *end;
        long t = strtol(p, &end, 10);
        if (end == p || *end != ',') {
            return false;
        }
        p = end + 1;
        long cc = strtol(p, &end, 10);
        if (end == p || (*end != '\n' && *end != '\r' && *end != '\0')) {
            return false;
        }
        p = end;

        if (t < 0 || t > PROFILE_MAX_TIME_S ||
            cc < PROFILE_TEMP_MIN_C * 100L || cc > PROFILE_TEMP_MAX_C * 100L) {
            return false;
        }
        out[n].t_s     = (int32_t)t;
        out[n].temp_cc = (int32_t)cc;
        n++;
    }
    *count = n;
    return true;
}

/* A name line plus up to 24 characters per point ("36000,-2000\n" is 12). */
#define PROFILE_BODY_MAX    (PROFILE_NAME_SIZE + 2 + PROFILE_MAX_POINTS * 24)

/* Read the whole request body as a string. If it does not fit, an error has
 * been sent already and the handler only returns the ESP_FAIL. */
static esp_err_t recv_body(httpd_req_t *req, char *body, size_t size)
{
    if (req->content_len >= size) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "request too large");
        return ESP_FAIL;
    }
    /* The body can arrive in several TCP pieces; keep reading until all
     * content_len bytes are in. A timeout just means "nothing yet". */
    size_t got = 0;
    while (got < req->content_len) {
        int r = httpd_req_recv(req, body + got, req->content_len - got);
        if (r == HTTPD_SOCK_ERR_TIMEOUT) {
            continue;
        }
        if (r <= 0) {
            return ESP_FAIL;
        }
        got += (size_t)r;
    }
    body[got] = '\0';
    return ESP_OK;
}

/* POST /api/profile?id=N. Example body for a three-point profile:
 *   0,2500
 *   90,15000
 *   240,24500
 * Read fully, parse and range-check everything, and only then save, so a bad
 * request never leaves a half-written profile in flash. */
static esp_err_t profile_post(httpd_req_t *req)
{
    char body[PROFILE_BODY_MAX];
    if (recv_body(req, body, sizeof(body)) != ESP_OK) {
        return ESP_FAIL;
    }
    int id = query_id(req);
    if (profile_store_name(id) == NULL) {
        return send_refused(req, "this profile no longer exists");
    }

    profile_point_t pts[PROFILE_MAX_POINTS];
    size_t n = 0;
    if (!parse_profile(body, pts, &n)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                            "bad profile: format, range or point count");
        return ESP_FAIL;
    }

    esp_err_t err = profile_store_save(id, pts, n);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "profile save: %s", esp_err_to_name(err));
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                            "cannot write the profile to flash");
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "profile %d saved, %u points", id, (unsigned)n);

    httpd_resp_set_type(req, "application/json");
    char resp[32];
    snprintf(resp, sizeof(resp), "{\"saved\":%u}", (unsigned)n);
    return httpd_resp_sendstr(req, resp);
}

/* POST /api/profiles?cmd=...
 *   select&id=N   make profile N the active one
 *   new           body: the name on the first line, then the points as in
 *                 POST /api/profile (none = empty). Becomes active. The page
 *                 uses it for both "New" and "Copy".
 *   rename&id=N   body: the new name
 *   delete&id=N   if it was active, another one becomes active
 * Success answers like GET /api/profile, a refusal is 409 with the reason. */
static esp_err_t profiles_post(httpd_req_t *req)
{
    char body[PROFILE_BODY_MAX];
    if (recv_body(req, body, sizeof(body)) != ESP_OK) {
        return ESP_FAIL;
    }
    char query[64] = "";
    char cmd[16]   = "";
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        httpd_query_key_value(query, "cmd", cmd, sizeof(cmd));
    }
    int id = query_id(req);

    const char *refused = NULL;
    if (strcmp(cmd, "select") == 0) {
        refused = profile_store_select(id);
    } else if (strcmp(cmd, "new") == 0) {
        /* Split off the first line; without a newline there are no points. */
        char *points = strchr(body, '\n');
        if (points != NULL) {
            *points++ = '\0';
        } else {
            points = body + strlen(body);
        }
        profile_point_t pts[PROFILE_MAX_POINTS];
        size_t n = 0;
        if (!parse_profile(points, pts, &n)) {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                                "bad profile: format, range or point count");
            return ESP_FAIL;
        }
        refused = profile_store_create(body, pts, n);
    } else if (strcmp(cmd, "rename") == 0) {
        refused = profile_store_rename(id, body);
    } else if (strcmp(cmd, "delete") == 0) {
        refused = profile_store_delete(id);
    } else {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "unknown command");
        return ESP_FAIL;
    }

    if (refused != NULL) {
        return send_refused(req, refused);
    }
    ESP_LOGI(TAG, "profiles: %s, active is now %d", cmd, profile_store_active());
    return send_profiles(req);
}

/* POST /api/control?cmd=start&id=N | stop | manual&power=<0..100 %>
 *                          | hold&temp=<whole C>
 * Start always runs the active profile. id says which one the page shows; if
 * another browser has selected a different one since, the start is refused
 * instead of heating with a profile the user does not see.
 * A refused command answers 409 with the reason as plain text. */
static esp_err_t control_post(httpd_req_t *req)
{
    char query[64] = "";
    char cmd[16]   = "";
    char val[16]   = "";
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        httpd_query_key_value(query, "cmd", cmd, sizeof(cmd));
        httpd_query_key_value(query, "power", val, sizeof(val));
    }

    const char *refused = NULL;
    if (strcmp(cmd, "start") == 0) {
        int id = query_id(req);
        if (id >= 0 && id != profile_store_active()) {
            refused = "another profile is active now, press Load from ESP";
        } else {
            refused = controller_start();
        }
    } else if (strcmp(cmd, "stop") == 0) {
        controller_stop();
    } else if (strcmp(cmd, "manual") == 0) {
        char *end;
        long pct = strtol(val, &end, 10);
        if (val[0] == '\0' || *end != '\0' || pct < 0 || pct > 100) {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "power must be 0..100");
            return ESP_FAIL;
        }
        refused = controller_manual((uint16_t)(pct * 10));
    } else if (strcmp(cmd, "hold") == 0) {
        char *end;
        httpd_query_key_value(query, "temp", val, sizeof(val));
        long c = strtol(val, &end, 10);
        if (val[0] == '\0' || *end != '\0' || c < 0 || c > PROFILE_TEMP_MAX_C) {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad temperature");
            return ESP_FAIL;
        }
        refused = controller_hold((int32_t)c * 100);
    } else {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "unknown command");
        return ESP_FAIL;
    }

    httpd_resp_set_type(req, "text/plain");
    if (refused != NULL) {
        httpd_resp_set_status(req, "409 Conflict");
        return httpd_resp_sendstr(req, refused);
    }
    return httpd_resp_sendstr(req, "ok");
}

/* POST /api/fan?cmd=start&speed=<0..100 %>[&vary=1] | stop
 * Only queues the command, as the inverter may take a while or not answer at
 * all. The outcome comes with the next /api/samples responses. */
static esp_err_t fan_post(httpd_req_t *req)
{
    char query[64] = "";
    char cmd[16]   = "";
    char val[16]   = "";
    char vary[4]   = "";
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        httpd_query_key_value(query, "cmd", cmd, sizeof(cmd));
        httpd_query_key_value(query, "speed", val, sizeof(val));
        httpd_query_key_value(query, "vary", vary, sizeof(vary));
    }

    if (strcmp(cmd, "start") == 0) {
        char *end;
        long pct = strtol(val, &end, 10);
        if (val[0] == '\0' || *end != '\0' || pct < 0 || pct > 100) {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "speed must be 0..100");
            return ESP_FAIL;
        }
        fan_start((uint8_t)pct, strcmp(vary, "1") == 0);
    } else if (strcmp(cmd, "stop") == 0) {
        fan_stop();
    } else {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "unknown command");
        return ESP_FAIL;
    }
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_sendstr(req, "ok");
}

/* The answer to both /api/settings requests. Integers in thousandths of the
 * unit in ctrl_params.h: {"params":[{"key":"gain","value":4100,"def":4100,
 * "min":100,"max":20000}, ...]} */
static esp_err_t settings_get(httpd_req_t *req)
{
    ctrl_params_t p;
    controller_get_params(&p);

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    emitter_t e = { .req = req, .len = 0, .err = ESP_OK };
    emit(&e, "{\"params\":[");
    for (int i = 0; i < CP_COUNT; i++) {
        const ctrl_param_info_t *inf = &ctrl_param_info[i];
        emit(&e, "%s{\"key\":\"%s\",\"value\":%" PRId32 ",\"def\":%" PRId32
                 ",\"min\":%" PRId32 ",\"max\":%" PRId32 "}",
             (i ? "," : ""), inf->key, p.v[i], inf->def, inf->min, inf->max);
    }
    emit(&e, "]}");
    emit_flush(&e);
    return (e.err != ESP_OK) ? e.err : httpd_resp_send_chunk(req, NULL, 0);
}

/* "key=value" lines. Parameters that are not named keep their value. */
static bool parse_settings(char *body, ctrl_params_t *p)
{
    char *save = NULL;
    for (char *line = strtok_r(body, "\r\n", &save); line != NULL;
         line = strtok_r(NULL, "\r\n", &save)) {
        char *val = strchr(line, '=');
        if (val == NULL) {
            return false;
        }
        *val++ = '\0';
        char *end;
        long v = strtol(val, &end, 10);
        int i = 0;
        while (i < CP_COUNT && strcmp(ctrl_param_info[i].key, line) != 0) {
            i++;
        }
        if (i == CP_COUNT || end == val || *end != '\0' ||
            v < ctrl_param_info[i].min || v > ctrl_param_info[i].max) {
            return false;
        }
        p->v[i] = (int32_t)v;
    }
    return true;
}

/* POST /api/settings. Nothing changes unless every line is valid. */
static esp_err_t settings_post(httpd_req_t *req)
{
    char body[256];
    if (recv_body(req, body, sizeof(body)) != ESP_OK) {
        return ESP_FAIL;
    }
    ctrl_params_t old, p;
    controller_get_params(&old);
    p = old;
    if (!parse_settings(body, &p)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                            "bad settings: format, name or range");
        return ESP_FAIL;
    }
    const char *refused = controller_set_params(&p);
    if (refused != NULL) {
        return send_refused(req, refused);
    }
    esp_err_t err = ctrl_params_save(&p);
    if (err != ESP_OK) {
        /* No run can have started since: that needs this same task. */
        controller_set_params(&old);
        ESP_LOGE(TAG, "settings save: %s", esp_err_to_name(err));
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                            "cannot write the settings to flash");
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "controller settings saved");
    return settings_get(req);
}

esp_err_t web_server_start(const char *chip_name, uint32_t period_ms)
{
    s_chip_name = chip_name;
    s_period_ms = period_ms;

    httpd_config_t cfg  = HTTPD_DEFAULT_CONFIG();
    cfg.server_port     = HTTP_PORT;
    cfg.stack_size      = 8192;     /* JSON building plus profile buffers */
    cfg.max_uri_handlers = 12;      /* 9 are registered below */
    cfg.lru_purge_enable = true;    /* drop the oldest idle socket if full */

    httpd_handle_t server = NULL;
    esp_err_t err = httpd_start(&server, &cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start failed: %s", esp_err_to_name(err));
        return err;
    }

    static const httpd_uri_t uri_index = {
        .uri = "/", .method = HTTP_GET, .handler = index_get,
    };
    static const httpd_uri_t uri_samples = {
        .uri = "/api/samples", .method = HTTP_GET, .handler = samples_get,
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &uri_index));
    static const httpd_uri_t uri_profile_get = {
        .uri = "/api/profile", .method = HTTP_GET, .handler = profile_get,
    };
    static const httpd_uri_t uri_profile_post = {
        .uri = "/api/profile", .method = HTTP_POST, .handler = profile_post,
    };
    static const httpd_uri_t uri_profiles = {
        .uri = "/api/profiles", .method = HTTP_POST, .handler = profiles_post,
    };
    static const httpd_uri_t uri_control = {
        .uri = "/api/control", .method = HTTP_POST, .handler = control_post,
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &uri_samples));
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &uri_control));
    static const httpd_uri_t uri_fan = {
        .uri = "/api/fan", .method = HTTP_POST, .handler = fan_post,
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &uri_fan));
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &uri_profile_get));
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &uri_profile_post));
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &uri_profiles));

    static const httpd_uri_t uri_settings_get = {
        .uri = "/api/settings", .method = HTTP_GET, .handler = settings_get,
    };
    static const httpd_uri_t uri_settings_post = {
        .uri = "/api/settings", .method = HTTP_POST, .handler = settings_post,
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &uri_settings_get));
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &uri_settings_post));

    ESP_LOGI(TAG, "listening on port %d", HTTP_PORT);
    return ESP_OK;
}
