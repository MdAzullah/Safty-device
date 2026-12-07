#include "geofence.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"

#include "device_state.h"
#include "pins_config.h"

static const char *TAG = "GEOFENCE";

typedef struct
{
    char name[32];
    double lat;                 // circle centre
    double lon;
    double radius_m;
    int corners;                // 0 = circle, else polygon corner count
    double pts[GEOFENCE_MAX_POINTS][2];   // polygon corners (lat, lon)
} zone_t;

static SemaphoreHandle_t s_lock = NULL;

static zone_t s_zones[GEOFENCE_MAX_ZONES];
static int s_zone_count = 0;
static uint32_t s_zones_hash = 0;

static geofence_state_t s_state = GEOFENCE_STATE_UNKNOWN;
static char s_zone_name[32] = "";
static double s_distance_m = 0.0;
static int s_outside_count = 0;

static bool s_exit_sms_sent = false;      // for the current excursion
static int64_t s_last_exit_sms_ms = 0;
static bool s_sms_pending = false;
static char s_sms[160];

#define GEOFENCE_REPORT_SLOTS 4
static geofence_report_t s_reports[GEOFENCE_REPORT_SLOTS];
static int s_report_count = 0;

#define GEOFENCE_NVS_NAMESPACE "geofence"
// Blob (strings are limited to 4000 bytes); "zones" held firmware 1.3.0's string.
#define GEOFENCE_NVS_KEY "zones_v2"
#define GEOFENCE_NVS_OLD_KEY "zones"

static bool s_restoring = false;   // loading from NVS: do not write it back

static void lock(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
}

static void unlock(void)
{
    xSemaphoreGive(s_lock);
}

static void save_zones_json(const char *json)
{
    nvs_handle_t nvs;
    if (nvs_open(GEOFENCE_NVS_NAMESPACE, NVS_READWRITE, &nvs) == ESP_OK)
    {
        nvs_set_blob(nvs, GEOFENCE_NVS_KEY, json, strlen(json) + 1);
        nvs_erase_key(nvs, GEOFENCE_NVS_OLD_KEY);
        nvs_commit(nvs);
        nvs_close(nvs);
    }
}

void geofence_init(void)
{
    if (s_lock == NULL)
    {
        s_lock = xSemaphoreCreateMutex();
    }

    nvs_handle_t nvs;
    if (nvs_open(GEOFENCE_NVS_NAMESPACE, NVS_READONLY, &nvs) != ESP_OK)
        return;

    static char json[4096];
    size_t len = sizeof(json);
    esp_err_t err = nvs_get_blob(nvs, GEOFENCE_NVS_KEY, json, &len);
    nvs_close(nvs);

    if (err == ESP_OK && len > 0 && json[len - 1] == '\0')
    {
        s_restoring = true;
        geofence_load_json(json);
        s_restoring = false;
    }
}

const char *geofence_state_name(geofence_state_t state)
{
    switch (state)
    {
        case GEOFENCE_STATE_NONE:
            return "none";
        case GEOFENCE_STATE_INSIDE:
            return "inside";
        case GEOFENCE_STATE_OUTSIDE:
            return "outside";
        case GEOFENCE_STATE_UNAVAILABLE:
            return "unavailable";
        default:
            return "unknown";
    }
}

// =========================================================
// JSON (fixed shape written by the dashboard)
// {"<id>":{"enabled":true,"lat":..,"lng":..,"name":"..","radiusM":..},
//  "<id>":{"type":"polygon","points":[lat,lng,lat,lng,...],...},...}
// =========================================================

static const char *find_value(const char *obj, const char *key)
{
    char pattern[24];
    snprintf(pattern, sizeof(pattern), "\"%s\":", key);
    const char *p = strstr(obj, pattern);
    if (p == NULL)
        return NULL;
    p += strlen(pattern);
    while (*p == ' ')
        p++;
    return p;
}

static bool parse_number(const char *obj, const char *key, double *out)
{
    const char *p = find_value(obj, key);
    if (p == NULL)
        return false;
    char *end = NULL;
    double v = strtod(p, &end);
    if (end == p)
        return false;
    *out = v;
    return true;
}

static void parse_name(const char *obj, char *out, size_t size)
{
    out[0] = '\0';
    const char *p = find_value(obj, "name");
    if (p == NULL || *p != '"')
        return;
    p++;

    size_t n = 0;
    while (*p != '\0' && *p != '"' && n < size - 1)
    {
        if (*p == '\\' && p[1] != '\0')
            p++;
        out[n++] = *p++;
    }
    out[n] = '\0';
}

static bool valid_coordinate(double lat, double lon)
{
    return lat >= -90.0 && lat <= 90.0 && lon >= -180.0 && lon <= 180.0;
}

// "points":[lat,lng,lat,lng,...] -> zone->pts. False unless 3+ valid corners.
static bool parse_points(const char *obj, zone_t *zone)
{
    const char *p = find_value(obj, "points");
    if (p == NULL || *p != '[')
        return false;
    p++;

    double values[GEOFENCE_MAX_POINTS * 2];
    int n = 0;

    while (*p != '\0' && *p != ']')
    {
        if (*p == ',' || *p == ' ')
        {
            p++;
            continue;
        }
        char *end = NULL;
        double v = strtod(p, &end);
        if (end == p || n >= GEOFENCE_MAX_POINTS * 2)
            return false;
        values[n++] = v;
        p = end;
    }

    if (n % 2 != 0 || n < 6)
        return false;

    zone->corners = n / 2;
    for (int i = 0; i < zone->corners; i++)
    {
        zone->pts[i][0] = values[2 * i];
        zone->pts[i][1] = values[2 * i + 1];
        if (!valid_coordinate(zone->pts[i][0], zone->pts[i][1]))
            return false;
    }
    return true;
}

static bool parse_zone(const char *obj, zone_t *zone, bool *enabled)
{
    const char *en = find_value(obj, "enabled");
    *enabled = (en == NULL) || strncmp(en, "false", 5) != 0;

    memset(zone, 0, sizeof(*zone));
    parse_name(obj, zone->name, sizeof(zone->name));
    if (zone->name[0] == '\0')
        snprintf(zone->name, sizeof(zone->name), "Safe zone");

    const char *type = find_value(obj, "type");
    if (type != NULL && strncmp(type, "\"polygon\"", 9) == 0)
    {
        return parse_points(obj, zone);
    }

    double radius = 0.0;
    if (!parse_number(obj, "lat", &zone->lat) ||
        !parse_number(obj, "lng", &zone->lon) ||
        !parse_number(obj, "radiusM", &radius))
    {
        return false;
    }

    if (zone->lat < -90.0 || zone->lat > 90.0 || zone->lon < -180.0 || zone->lon > 180.0 ||
        radius < 10.0 || radius > 100000.0)
    {
        return false;
    }

    zone->radius_m = radius;
    return true;
}

static uint32_t hash_text(const char *s)
{
    uint32_t h = 2166136261u;
    for (; *s; ++s)
        h = (h ^ (uint8_t)*s) * 16777619u;
    return h;
}

int geofence_load_json(const char *json)
{
    if (json == NULL)
        return -1;

    while (*json == ' ' || *json == '\r' || *json == '\n')
        json++;

    // Static: ~2.5 KB, too large for the app_main stack (first call at boot).
    // Only the cloud task calls this after boot, so it is never re-entered.
    static zone_t zones[GEOFENCE_MAX_ZONES];
    int count = 0;

    if (strncmp(json, "null", 4) != 0)
    {
        if (*json != '{')
            return -1;

        // Walk the top-level object; each depth-2 object is one zone.
        int depth = 0;
        bool in_string = false;
        const char *zone_start = NULL;

        for (const char *p = json; *p; ++p)
        {
            if (in_string)
            {
                if (*p == '\\' && p[1] != '\0')
                    p++;
                else if (*p == '"')
                    in_string = false;
                continue;
            }

            if (*p == '"')
            {
                in_string = true;
            }
            else if (*p == '{')
            {
                depth++;
                if (depth == 2)
                    zone_start = p;
            }
            else if (*p == '}')
            {
                if (depth == 2 && zone_start != NULL)
                {
                    char obj[768];
                    size_t len = (size_t)(p - zone_start + 1);
                    if (len < sizeof(obj))
                    {
                        memcpy(obj, zone_start, len);
                        obj[len] = '\0';

                        bool enabled = true;
                        if (count < GEOFENCE_MAX_ZONES && parse_zone(obj, &zones[count], &enabled) && enabled)
                        {
                            count++;
                        }
                    }
                    zone_start = NULL;
                }
                depth--;
                if (depth < 0)
                    return -1;
            }
        }

        if (depth != 0)
            return -1;
    }

    uint32_t h = hash_text(json);

    lock();
    bool changed = (h != s_zones_hash) || s_state == GEOFENCE_STATE_UNAVAILABLE;
    if (changed)
    {
        memcpy(s_zones, zones, sizeof(zone_t) * (size_t)count);
        s_zone_count = count;
        s_zones_hash = h;
        // Fresh start against the new zones: no alert for the first verdict.
        s_state = count > 0 ? GEOFENCE_STATE_UNKNOWN : GEOFENCE_STATE_NONE;
        s_outside_count = 0;
        s_zone_name[0] = '\0';
    }
    unlock();

    if (changed)
    {
        if (!s_restoring)
            save_zones_json(json);
        ESP_LOGI(TAG, "%d safe zone(s) loaded", count);
    }
    return count;
}

void geofence_set_unavailable(void)
{
    lock();
    s_state = GEOFENCE_STATE_UNAVAILABLE;
    s_zones_hash = 0;
    unlock();
}

// =========================================================
// EVALUATION
// =========================================================

// Signed distance to the zone edge in metres: negative inside.
static double zone_excess_m(const zone_t *z, double lat, double lon)
{
    if (z->corners == 0)
    {
        return device_distance_m(lat, lon, z->lat, z->lon) - z->radius_m;
    }

    // Local flat projection around the fix (metres); fine for zones of a
    // few kilometres.
    const double m_per_deg = 111320.0;
    const double kx = m_per_deg * cos(lat * M_PI / 180.0);

    bool inside = false;
    double best = 1e12;

    for (int i = 0, j = z->corners - 1; i < z->corners; j = i++)
    {
        double xi = (z->pts[i][1] - lon) * kx, yi = (z->pts[i][0] - lat) * m_per_deg;
        double xj = (z->pts[j][1] - lon) * kx, yj = (z->pts[j][0] - lat) * m_per_deg;

        // Ray casting from the fix (origin) along +x.
        if ((yi > 0.0) != (yj > 0.0) && (xj - xi) * (0.0 - yi) / (yj - yi) + xi > 0.0)
            inside = !inside;

        // Distance from the origin to segment i-j.
        double dx = xj - xi, dy = yj - yi;
        double len2 = dx * dx + dy * dy;
        double t = (len2 > 0.0) ? -(xi * dx + yi * dy) / len2 : 0.0;
        t = t < 0.0 ? 0.0 : (t > 1.0 ? 1.0 : t);
        double px = xi + t * dx, py = yi + t * dy;
        double d = sqrt(px * px + py * py);
        if (d < best)
            best = d;
    }

    return inside ? -best : best;
}

static void queue_sms(const char *text)
{
    snprintf(s_sms, sizeof(s_sms), "%s", text);
    s_sms_pending = true;
}

// Called with the lock held. The oldest report is dropped when full.
static void queue_report(geofence_event_t event, double lat, double lon, double distance_m)
{
    if (s_report_count == GEOFENCE_REPORT_SLOTS)
    {
        memmove(&s_reports[0], &s_reports[1], sizeof(s_reports[0]) * (GEOFENCE_REPORT_SLOTS - 1));
        s_report_count--;
    }

    geofence_report_t *r = &s_reports[s_report_count++];
    r->event = event;
    snprintf(r->zone, sizeof(r->zone), "%s", s_zone_name);
    r->lat = lat;
    r->lon = lon;
    r->distance_m = distance_m;
    r->at_ms = device_uptime_ms();
}

geofence_event_t geofence_evaluate(double lat, double lon, double hdop)
{
    lock();

    if (s_zone_count == 0 || s_state == GEOFENCE_STATE_NONE || s_state == GEOFENCE_STATE_UNAVAILABLE)
    {
        unlock();
        return GEOFENCE_EVENT_NONE;
    }

    // Nearest edge: negative = inside that zone.
    int nearest = 0;
    double best = 1e12;
    for (int i = 0; i < s_zone_count; i++)
    {
        double excess = zone_excess_m(&s_zones[i], lat, lon);
        if (excess < best)
        {
            best = excess;
            nearest = i;
        }
    }

    // HDOP x 5 m approximates the horizontal error; unknown accuracy gets 15 m.
    double margin = GEOFENCE_EXIT_MARGIN_M + ((hdop > 0.0) ? hdop * 5.0 : 15.0);
    geofence_event_t event = GEOFENCE_EVENT_NONE;
    geofence_state_t previous = s_state;

    snprintf(s_zone_name, sizeof(s_zone_name), "%s", s_zones[nearest].name);
    s_distance_m = best;

    if (best <= 0.0)
    {
        s_outside_count = 0;
        s_state = GEOFENCE_STATE_INSIDE;
        if (previous == GEOFENCE_STATE_OUTSIDE)
        {
            event = GEOFENCE_EVENT_ENTER;
        }
    }
    else if (best > margin)
    {
        if (++s_outside_count >= GEOFENCE_EXIT_CONFIRM_FIXES && previous != GEOFENCE_STATE_OUTSIDE)
        {
            s_state = GEOFENCE_STATE_OUTSIDE;
            // Leaving is an event; being outside at the first verdict is not.
            if (previous == GEOFENCE_STATE_INSIDE)
            {
                event = GEOFENCE_EVENT_EXIT;
            }
        }
    }
    else
    {
        s_outside_count = 0; // edge band: keep the current verdict
    }

    if (event != GEOFENCE_EVENT_NONE)
    {
        queue_report(event, lat, lon, best);
    }

#if GEOFENCE_SMS
    int64_t now = device_uptime_ms();
    char text[160];

    if (event == GEOFENCE_EVENT_EXIT)
    {
        s_exit_sms_sent = false;
        if (s_last_exit_sms_ms == 0 || now - s_last_exit_sms_ms >= GEOFENCE_SMS_COOLDOWN_MS)
        {
            snprintf(text, sizeof(text),
                     "%s left safe zone %s (%.0f m outside). https://maps.google.com/?q=%.6f,%.6f",
                     DEVICE_NAME, s_zone_name, best, lat, lon);
            queue_sms(text);
            s_exit_sms_sent = true;
            s_last_exit_sms_ms = now;
        }
    }
    else if (event == GEOFENCE_EVENT_ENTER && s_exit_sms_sent)
    {
        snprintf(text, sizeof(text), "%s is back inside safe zone %s.", DEVICE_NAME, s_zone_name);
        queue_sms(text);
        s_exit_sms_sent = false;
    }
#endif

    unlock();

    if (event != GEOFENCE_EVENT_NONE)
    {
        ESP_LOGW(TAG, "%s safe zone %s (%.0f m from edge)",
                 event == GEOFENCE_EVENT_EXIT ? "LEFT" : "Back inside", s_zone_name, best);
    }
    return event;
}

void geofence_get_status(geofence_status_t *out)
{
    if (out == NULL)
        return;

    lock();
    out->state = s_state;
    snprintf(out->zone, sizeof(out->zone), "%s", s_zone_name);
    out->distance_m = s_distance_m;
    out->zone_count = s_zone_count;
    unlock();
}

bool geofence_peek_sms(char *out, size_t size)
{
    lock();
    bool pending = s_sms_pending;
    if (pending)
    {
        // The modem's GSM character set has no UTF-8; replace other bytes.
        size_t n = 0;
        for (const char *p = s_sms; *p && n < size - 1; ++p)
        {
            unsigned char c = (unsigned char)*p;
            out[n++] = (c >= 0x20 && c < 0x7F) ? (char)c : '?';
        }
        out[n] = '\0';
    }
    unlock();
    return pending;
}

void geofence_sms_done(void)
{
    lock();
    s_sms_pending = false;
    unlock();
}

bool geofence_peek_report(geofence_report_t *out)
{
    lock();
    bool pending = s_report_count > 0;
    if (pending && out != NULL)
    {
        *out = s_reports[0];
    }
    unlock();
    return pending;
}

void geofence_report_done(void)
{
    lock();
    if (s_report_count > 0)
    {
        memmove(&s_reports[0], &s_reports[1], sizeof(s_reports[0]) * (size_t)(s_report_count - 1));
        s_report_count--;
    }
    unlock();
}
