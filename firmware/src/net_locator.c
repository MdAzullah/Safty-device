#include "net_locator.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"

#include "device_state.h"
#include "pins_config.h"

static const char *TAG = "NET_LOC";

#define DAY_MS 86400000LL

// Read by the location engine from several tasks; written by the cloud task.
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static net_fix_t s_fix;
static net_stats_t s_stats;

// Access points (or cell) behind the current answer
static uint8_t s_fix_bssid[NET_LOC_MAX_APS][6];
static int s_fix_aps = 0;
static int s_fix_cid = 0;

// The request in flight (committed when it is answered)
static uint8_t s_req_bssid[NET_LOC_MAX_APS][6];
static int s_req_aps = 0;
static int s_req_cid = 0;
static int64_t s_req_ms = 0;

static int64_t s_next_allowed_ms = 0;
static int64_t s_day_start_ms = 0;
static int s_day_count = 0;

bool net_locator_enabled(void)
{
    return GEOLOCATION_API_KEY[0] != '\0';
}

// Locally administered addresses are phone hotspots and randomised MACs:
// they move with people and would place the device wherever they were seen.
static bool usable_ap(const wifi_obs_t *o)
{
    return (o->bssid[0] & 0x02) == 0 && !o->no_online;
}

// Share of the current answer's access points heard in this scan.
static float share_heard(const wifi_obs_t *scan, int count)
{
    if (s_fix_aps == 0)
        return 0.0f;
    int heard = 0;
    for (int i = 0; i < s_fix_aps; i++)
    {
        for (int k = 0; k < count; k++)
        {
            if (memcmp(scan[k].bssid, s_fix_bssid[i], 6) == 0)
            {
                heard++;
                break;
            }
        }
    }
    return (float)heard / (float)s_fix_aps;
}

bool net_locator_prepare(const wifi_obs_t *scan, int count,
                         int mcc, int mnc, int lac, int cid,
                         int64_t now, char *out, size_t size)
{
    if (!net_locator_enabled() || size == 0)
        return false;

    // The scan is sorted strongest first.
    const wifi_obs_t *aps[NET_LOC_MAX_APS];
    int n = 0;
    for (int i = 0; i < count && n < NET_LOC_MAX_APS; i++)
    {
        if (usable_ap(&scan[i]))
            aps[n++] = &scan[i];
    }
    bool use_wifi = n >= NET_LOC_MIN_APS;
    // The cell alone is km-level; with Wi-Fi it would only add risk (the
    // A9G's MNC format is not verified).
    bool use_cell = !use_wifi && NET_LOC_USE_CELL && mcc > 0 && cid > 0;
    if (!use_wifi && !use_cell)
        return false;

    bool due;
    portENTER_CRITICAL(&s_mux);
    bool same = s_fix.valid &&
                (use_wifi ? (s_fix_aps > 0 && share_heard(scan, count) >= NET_LOC_SAME_PLACE_SHARE)
                          : (s_fix_aps == 0 && s_fix_cid == cid));
    if (same)
        s_fix.seen_ms = now;
    due = !same || now - s_fix.queried_ms >= NET_LOC_REFRESH_MS;
    if (due && now < s_next_allowed_ms)
        due = false;
    if (s_day_count > 0 && now - s_day_start_ms >= DAY_MS)
    {
        s_day_count = 0;
        s_stats.limited = false;
    }
    bool newly_limited = false;
    if (due && s_day_count >= NET_LOC_MAX_PER_DAY)
    {
        due = false;
        newly_limited = !s_stats.limited;
        s_stats.limited = true;
    }
    portEXIT_CRITICAL(&s_mux);

    if (newly_limited)
        ESP_LOGW(TAG, "Daily limit of %d online position requests reached; paused until the 24 h window ends.",
                 NET_LOC_MAX_PER_DAY);
    if (!due)
        return false;

    // considerIp false: the answer would otherwise be the location of the
    // home router's internet provider, which can be far away.
    int len = snprintf(out, size, "{\"considerIp\":false");
    if (use_cell && len > 0 && (size_t)len < size)
    {
        len += snprintf(out + len, size - (size_t)len,
                        ",\"radioType\":\"gsm\",\"cellTowers\":[{\"cellId\":%d,\"locationAreaCode\":%d,"
                        "\"mobileCountryCode\":%d,\"mobileNetworkCode\":%d}]",
                        cid, lac, mcc, mnc);
    }
    if (use_wifi && len > 0 && (size_t)len < size)
    {
        len += snprintf(out + len, size - (size_t)len, ",\"wifiAccessPoints\":[");
        for (int i = 0; i < n && len > 0 && (size_t)len < size; i++)
        {
            const uint8_t *b = aps[i]->bssid;
            len += snprintf(out + len, size - (size_t)len,
                            "%s{\"macAddress\":\"%02x:%02x:%02x:%02x:%02x:%02x\",\"signalStrength\":%d,\"channel\":%u}",
                            i ? "," : "", b[0], b[1], b[2], b[3], b[4], b[5],
                            aps[i]->rssi, aps[i]->channel);
        }
        if (len > 0 && (size_t)len < size)
            len += snprintf(out + len, size - (size_t)len, "]");
    }
    if (len > 0 && (size_t)len < size)
        len += snprintf(out + len, size - (size_t)len, "}");
    if (len <= 0 || (size_t)len >= size)
    {
        ESP_LOGE(TAG, "Request body too large");
        return false;
    }

    portENTER_CRITICAL(&s_mux);
    s_req_aps = use_wifi ? n : 0;
    for (int i = 0; i < s_req_aps; i++)
        memcpy(s_req_bssid[i], aps[i]->bssid, 6);
    s_req_cid = cid;
    s_req_ms = now;
    if (s_day_count == 0)
        s_day_start_ms = now;
    s_day_count++;
    s_stats.requests++;
    s_next_allowed_ms = now + NET_LOC_MIN_INTERVAL_MS;
    portEXIT_CRITICAL(&s_mux);
    return true;
}

// Number after "key": in a flat reply.
static bool reply_number(const char *json, const char *key, double *out)
{
    char pattern[24];
    snprintf(pattern, sizeof(pattern), "\"%s\"", key);
    const char *p = json ? strstr(json, pattern) : NULL;
    if (p == NULL)
        return false;
    p = strchr(p + strlen(pattern), ':');
    if (p == NULL)
        return false;
    char *end = NULL;
    *out = strtod(p + 1, &end);
    return end != p + 1;
}

// Google's error message, for the log (reason for a 400/403/429).
static void reply_message(const char *json, char *out, size_t size)
{
    out[0] = '\0';
    const char *p = json ? strstr(json, "\"message\"") : NULL;
    if (p == NULL || (p = strchr(p + 9, '"')) == NULL)
        return;
    p++;
    size_t n = 0;
    while (*p && *p != '"' && n < size - 1)
        out[n++] = *p++;
    out[n] = '\0';
}

void net_locator_result(int status, const char *reply, int64_t now)
{
    double lat = 0.0, lon = 0.0, acc = 0.0;
    bool parsed = status == 200 &&
                  reply_number(reply, "lat", &lat) &&
                  reply_number(reply, "lng", &lon) &&
                  reply_number(reply, "accuracy", &acc) &&
                  lat >= -90.0 && lat <= 90.0 && lon >= -180.0 && lon <= 180.0 &&
                  !(lat == 0.0 && lon == 0.0);

    portENTER_CRITICAL(&s_mux);
    s_stats.last_status = status;
    int aps = s_req_aps;
    if (parsed && acc > 0.0 && acc <= NET_LOC_MAX_ACCURACY_M)
    {
        s_fix.valid = true;
        s_fix.lat = lat;
        s_fix.lon = lon;
        s_fix.accuracy_m = (int)(acc + 0.5);
        s_fix.via_wifi = aps > 0;
        s_fix.aps = aps;
        s_fix.queried_ms = s_req_ms;
        s_fix.seen_ms = s_req_ms;
        memcpy(s_fix_bssid, s_req_bssid, sizeof(s_fix_bssid));
        s_fix_aps = aps;
        s_fix_cid = s_req_cid;
        s_stats.ok++;
    }
    else if (parsed || status == 404)
    {
        // No position known for these access points (or too imprecise)
        s_fix.valid = false;
        s_stats.not_found++;
        s_next_allowed_ms = now + NET_LOC_NOT_FOUND_BACKOFF_MS;
    }
    else
    {
        s_stats.failed++;
        bool denied = status == 400 || status == 403 || status == 429;
        s_next_allowed_ms = now + (denied ? NET_LOC_DENIED_BACKOFF_MS : NET_LOC_ERROR_BACKOFF_MS);
    }
    portEXIT_CRITICAL(&s_mux);

    if (parsed && acc > 0.0 && acc <= NET_LOC_MAX_ACCURACY_M)
    {
        ESP_LOGI(TAG, "Online position: +-%d m from %s", (int)(acc + 0.5),
                 aps > 0 ? "Wi-Fi" : "the serving cell");
    }
    else if (parsed || status == 404)
    {
        ESP_LOGW(TAG, "Online position: not known here%s", parsed ? " (too imprecise)" : "");
    }
    else
    {
        char message[96];
        reply_message(reply, message, sizeof(message));
        ESP_LOGW(TAG, "Online position request failed (HTTP %d)%s%s", status,
                 message[0] ? ": " : "", message);
        if (status == 400 || status == 403)
            ESP_LOGW(TAG, "Check GEOLOCATION_API_KEY: Geolocation API enabled, billing set up, key restrictions.");
    }
}

bool net_locator_get(net_fix_t *out, int64_t max_age_ms)
{
    int64_t now = device_uptime_ms();
    portENTER_CRITICAL(&s_mux);
    *out = s_fix;
    portEXIT_CRITICAL(&s_mux);
    return out->valid && now - out->seen_ms <= max_age_ms;
}

void net_locator_stats(net_stats_t *out)
{
    portENTER_CRITICAL(&s_mux);
    *out = s_stats;
    portEXIT_CRITICAL(&s_mux);
}
