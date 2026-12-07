#include "wifi_locator.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"

#include "device_state.h"
#include "pins_config.h"

static const char *TAG = "WIFI_LOC";

#define MAX_SCAN 20
#define MAX_REFS 16
#define MAX_REF_APS 20
#define NVS_NAMESPACE "wifiloc"
#define NVS_KEY "places"

// One surveyed reference point: averaged RSSI per access point.
typedef struct
{
    char name[24];
    double lat;
    double lon;
    int radius_m;
    int count;
    uint8_t bssid[MAX_REF_APS][6];
    int8_t mean[MAX_REF_APS];
} ref_t;

static SemaphoreHandle_t s_lock = NULL;

static wifi_obs_t s_scan[MAX_SCAN];
static int s_scan_count = 0;
static int64_t s_scan_ms = 0;

// Previous scan, merged with the latest for matching (a single scan often
// misses weak access points).
static wifi_obs_t s_prev[MAX_SCAN];
static int s_prev_count = 0;
static int64_t s_prev_ms = 0;

static ref_t s_refs[MAX_REFS];
static int s_ref_count = 0;
static uint32_t s_refs_hash = 0;
static const char *s_places_state = "none";
static bool s_restoring = false;

static wifi_match_t s_match;

static void lock(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
}

static void unlock(void)
{
    xSemaphoreGive(s_lock);
}

// =========================================================
// MATCHING (weighted k-nearest neighbours on RSSI)
// =========================================================

typedef struct
{
    int ref;
    float distance;
    float overlap;
    int common;
} candidate_t;

static int find_obs(const wifi_obs_t *obs, int n, const uint8_t *bssid)
{
    for (int i = 0; i < n; i++)
    {
        if (memcmp(obs[i].bssid, bssid, 6) == 0)
            return i;
    }
    return -1;
}

static float ap_weight(float dbm)
{
    float w = (dbm - WIFI_FP_WEAK_DBM) / WIFI_FP_WEIGHT_SPAN_DB;
    return w < WIFI_FP_MIN_WEIGHT ? WIFI_FP_MIN_WEIGHT : (w > 1.0f ? 1.0f : w);
}

// Latest scan merged with the previous one when recent: union of APs,
// RSSI averaged where both heard it.
static int merged_scan(wifi_obs_t *out)
{
    int n = s_scan_count;
    memcpy(out, s_scan, sizeof(wifi_obs_t) * (size_t)n);
    if (s_prev_count == 0 || s_scan_ms - s_prev_ms > WIFI_FP_MERGE_WINDOW_MS)
        return n;
    for (int i = 0; i < s_prev_count; i++)
    {
        int j = find_obs(out, n, s_prev[i].bssid);
        if (j >= 0)
            out[j].rssi = (int8_t)((out[j].rssi + s_prev[i].rssi) / 2);
        else if (n < MAX_SCAN * 2)
            out[n++] = s_prev[i];
    }
    return n;
}

// Called with the lock held.
static void match_scan(void)
{
    memset(&s_match, 0, sizeof(s_match));
    if (s_ref_count == 0 || s_scan_count == 0)
        return;

    static wifi_obs_t obs[MAX_SCAN * 2];
    int n_obs = merged_scan(obs);

    candidate_t cand[MAX_REFS];
    int n_cand = 0;

    for (int r = 0; r < s_ref_count; r++)
    {
        const ref_t *ref = &s_refs[r];
        int common = 0;
        double common_w = 0.0;
        double total_w = 0.0;
        double sumsq = 0.0;
        double terms = 0.0;
        bool seen[MAX_SCAN * 2] = {false};

        // Weighted by AP strength: missing a weak, distant AP costs little.
        for (int a = 0; a < ref->count; a++)
        {
            double w = ap_weight(ref->mean[a]);
            int i = find_obs(obs, n_obs, ref->bssid[a]);
            double o = WIFI_FP_MISSING_DBM;
            if (i >= 0)
            {
                o = obs[i].rssi;
                seen[i] = true;
                common++;
                common_w += w;
            }
            total_w += w;
            double d = o - ref->mean[a];
            sumsq += w * d * d;
            terms += w;
        }

        // Strong access points the reference never saw count against it,
        // at half weight (neighbours' networks come and go).
        for (int i = 0; i < n_obs; i++)
        {
            if (!seen[i] && obs[i].rssi > WIFI_FP_UNEXPECTED_DBM)
            {
                double w = 0.5 * ap_weight(obs[i].rssi);
                double d = obs[i].rssi - WIFI_FP_MISSING_DBM;
                sumsq += w * d * d;
                terms += w;
            }
        }

        float overlap = total_w > 0.0 ? (float)(common_w / total_w) : 0.0f;
        if (common < WIFI_FP_MIN_COMMON || overlap < WIFI_FP_MIN_OVERLAP)
            continue;

        cand[n_cand].ref = r;
        cand[n_cand].distance = (float)sqrt(sumsq / terms);
        cand[n_cand].overlap = overlap;
        cand[n_cand].common = common;
        n_cand++;
    }

    if (n_cand == 0)
        return;

    // Sort by distance (few candidates: insertion sort).
    for (int i = 1; i < n_cand; i++)
    {
        candidate_t c = cand[i];
        int j = i - 1;
        while (j >= 0 && cand[j].distance > c.distance)
        {
            cand[j + 1] = cand[j];
            j--;
        }
        cand[j + 1] = c;
    }

    int k = n_cand < WIFI_FP_K ? n_cand : WIFI_FP_K;
    double wsum = 0.0, lat = 0.0, lon = 0.0;
    double best_place_w = 0.0;
    int best_place_ref = cand[0].ref;

    for (int i = 0; i < k; i++)
    {
        double w = 1.0 / (cand[i].distance + 1.0);
        wsum += w;
        lat += s_refs[cand[i].ref].lat * w;
        lon += s_refs[cand[i].ref].lon * w;
    }
    // The place with the largest share of the weight names the result.
    for (int i = 0; i < k; i++)
    {
        double place_w = 0.0;
        for (int j = 0; j < k; j++)
        {
            if (strcmp(s_refs[cand[i].ref].name, s_refs[cand[j].ref].name) == 0)
                place_w += 1.0 / (cand[j].distance + 1.0);
        }
        if (place_w > best_place_w)
        {
            best_place_w = place_w;
            best_place_ref = cand[i].ref;
        }
    }

    float conf_distance = 1.0f - (cand[0].distance - WIFI_FP_GOOD_DB) / WIFI_FP_SPAN_DB;
    conf_distance = conf_distance < 0.0f ? 0.0f : (conf_distance > 1.0f ? 1.0f : conf_distance);
    float share = (float)(best_place_w / wsum);
    float confidence = conf_distance * cand[0].overlap * share;

    if (confidence < WIFI_FP_NEAR_CONFIDENCE)
        return; // not reliable enough to show at all

    s_match.valid = true;
    s_match.exact = confidence >= WIFI_FP_EXACT_CONFIDENCE && cand[0].common >= WIFI_FP_EXACT_MIN_COMMON;
    snprintf(s_match.place, sizeof(s_match.place), "%s", s_refs[best_place_ref].name);
    s_match.lat = lat / wsum;
    s_match.lon = lon / wsum;
    s_match.confidence = confidence;
    s_match.common = cand[0].common;
    s_match.distance_db = cand[0].distance;
    s_match.accuracy_m = s_match.exact ? s_refs[best_place_ref].radius_m
                                       : (int)(15.0f + (1.0f - confidence) * 60.0f);
    s_match.scan_ms = s_scan_ms;
}

// =========================================================
// SCAN
// =========================================================

void wifi_locator_set_scan(const wifi_obs_t *obs, int count)
{
    if (count > MAX_SCAN)
        count = MAX_SCAN;

    lock();
    memcpy(s_prev, s_scan, sizeof(wifi_obs_t) * (size_t)s_scan_count);
    s_prev_count = s_scan_count;
    s_prev_ms = s_scan_ms;
    memcpy(s_scan, obs, sizeof(wifi_obs_t) * (size_t)count);
    s_scan_count = count;
    s_scan_ms = device_uptime_ms();

    // Strongest first (for the upload)
    for (int i = 1; i < s_scan_count; i++)
    {
        wifi_obs_t o = s_scan[i];
        int j = i - 1;
        while (j >= 0 && s_scan[j].rssi < o.rssi)
        {
            s_scan[j + 1] = s_scan[j];
            j--;
        }
        s_scan[j + 1] = o;
    }

    match_scan();
    wifi_match_t m = s_match;
    unlock();

    if (m.valid)
    {
        ESP_LOGI(TAG, "%s %s (confidence %.2f, %d common APs, %.1f dB)",
                 m.exact ? "At" : "Near", m.place, m.confidence, m.common, m.distance_db);
    }
}

bool wifi_locator_scan_string(char *out, size_t size, int64_t *age_ms, int *count)
{
    lock();
    bool have = s_scan_count > 0;
    size_t len = 0;
    out[0] = '\0';
    int n = s_scan_count < WIFI_SCAN_UPLOAD_APS ? s_scan_count : WIFI_SCAN_UPLOAD_APS;
    for (int i = 0; i < n; i++)
    {
        const uint8_t *b = s_scan[i].bssid;
        int w = snprintf(out + len, size - len, "%s%02x%02x%02x%02x%02x%02x/%d/%u",
                         i ? ";" : "", b[0], b[1], b[2], b[3], b[4], b[5],
                         s_scan[i].rssi, s_scan[i].channel);
        if (w < 0 || (size_t)w >= size - len)
            break;
        len += (size_t)w;
    }
    if (age_ms)
        *age_ms = have ? device_uptime_ms() - s_scan_ms : 0;
    if (count)
        *count = s_scan_count;
    unlock();
    return have;
}

int wifi_locator_get_scan(wifi_obs_t *out, int max)
{
    lock();
    int n = s_scan_count < max ? s_scan_count : max;
    memcpy(out, s_scan, sizeof(wifi_obs_t) * (size_t)n);
    unlock();
    return n;
}

bool wifi_locator_get_match(wifi_match_t *out, int64_t max_age_ms)
{
    lock();
    bool ok = s_match.valid && (device_uptime_ms() - s_match.scan_ms) <= max_age_ms;
    if (ok && out)
        *out = s_match;
    unlock();
    return ok;
}

const char *wifi_locator_places_state(void)
{
    return s_places_state;
}

// =========================================================
// PLACES JSON (written by the dashboard)
// {"<id>":{"name":"Home","lat":..,"lng":..,"radiusM":15,
//          "aps":"aabbccddeeff/-55;001122334455/-71;..."},...}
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

static void parse_string(const char *obj, const char *key, char *out, size_t size)
{
    out[0] = '\0';
    const char *p = find_value(obj, key);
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

static int hexval(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

static bool parse_ref(const char *obj, ref_t *ref)
{
    memset(ref, 0, sizeof(*ref));
    double radius = 15.0;
    if (!parse_number(obj, "lat", &ref->lat) || !parse_number(obj, "lng", &ref->lon))
        return false;
    if (ref->lat < -90.0 || ref->lat > 90.0 || ref->lon < -180.0 || ref->lon > 180.0)
        return false;
    parse_number(obj, "radiusM", &radius);
    ref->radius_m = (radius >= 5.0 && radius <= 500.0) ? (int)radius : 15;
    parse_string(obj, "name", ref->name, sizeof(ref->name));
    if (ref->name[0] == '\0')
        snprintf(ref->name, sizeof(ref->name), "Place");

    const char *p = find_value(obj, "aps");
    if (p == NULL || *p != '"')
        return false;
    p++;
    while (*p && *p != '"' && ref->count < MAX_REF_APS)
    {
        uint8_t b[6];
        bool ok = true;
        for (int i = 0; i < 6 && ok; i++)
        {
            int hi = hexval(p[0]), lo = hexval(p[1]);
            ok = hi >= 0 && lo >= 0;
            b[i] = (uint8_t)(hi << 4 | lo);
            p += 2;
        }
        if (!ok || *p != '/')
            return ref->count >= WIFI_FP_MIN_COMMON;
        p++;
        long mean = strtol(p, (char **)&p, 10);
        while (*p && *p != ';' && *p != '"')
            p++; // skip optional extra fields
        if (mean > -100 && mean < 0)
        {
            memcpy(ref->bssid[ref->count], b, 6);
            ref->mean[ref->count] = (int8_t)mean;
            ref->count++;
        }
        if (*p == ';')
            p++;
    }
    return ref->count >= WIFI_FP_MIN_COMMON;
}

static uint32_t hash_text(const char *s)
{
    uint32_t h = 2166136261u;
    for (; *s; ++s)
        h = (h ^ (uint8_t)*s) * 16777619u;
    return h;
}

static void save_places(const char *json)
{
    nvs_handle_t nvs;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs) == ESP_OK)
    {
        nvs_set_blob(nvs, NVS_KEY, json, strlen(json) + 1);
        nvs_commit(nvs);
        nvs_close(nvs);
    }
}

int wifi_locator_load_json(const char *json)
{
    if (json == NULL)
        return -1;
    while (*json == ' ' || *json == '\r' || *json == '\n')
        json++;

    // Static: too large for the app_main stack (first call at boot).
    static ref_t refs[MAX_REFS];
    int count = 0;

    if (strncmp(json, "null", 4) != 0)
    {
        if (*json != '{')
            return -1;

        int depth = 0;
        bool in_string = false;
        const char *start = NULL;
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
                if (++depth == 2)
                    start = p;
            }
            else if (*p == '}')
            {
                if (depth == 2 && start != NULL)
                {
                    static char obj[1024];
                    size_t len = (size_t)(p - start + 1);
                    if (len < sizeof(obj) && count < MAX_REFS)
                    {
                        memcpy(obj, start, len);
                        obj[len] = '\0';
                        if (parse_ref(obj, &refs[count]))
                            count++;
                    }
                    start = NULL;
                }
                if (--depth < 0)
                    return -1;
            }
        }
        if (depth != 0)
            return -1;
    }

    uint32_t h = hash_text(json);
    lock();
    bool changed = h != s_refs_hash || strcmp(s_places_state, "unavailable") == 0;
    if (changed)
    {
        memcpy(s_refs, refs, sizeof(ref_t) * (size_t)count);
        s_ref_count = count;
        s_refs_hash = h;
        s_places_state = count > 0 ? "loaded" : "none";
        match_scan();
    }
    unlock();

    if (changed)
    {
        if (!s_restoring)
            save_places(json);
        ESP_LOGI(TAG, "%d Wi-Fi reference point(s) loaded", count);
    }
    return count;
}

void wifi_locator_set_unavailable(void)
{
    lock();
    // Keep places restored from NVS: offline recognition still works.
    if (s_ref_count == 0)
        s_places_state = "unavailable";
    unlock();
}

void wifi_locator_init(void)
{
    if (s_lock == NULL)
        s_lock = xSemaphoreCreateMutex();

    nvs_handle_t nvs;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &nvs) != ESP_OK)
        return;
    static char json[8192];
    size_t len = sizeof(json);
    esp_err_t err = nvs_get_blob(nvs, NVS_KEY, json, &len);
    nvs_close(nvs);
    if (err == ESP_OK && len > 0 && json[len - 1] == '\0')
    {
        s_restoring = true;
        wifi_locator_load_json(json);
        s_restoring = false;
    }
}
