#include "location_engine.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "device_state.h"
#include "net_locator.h"
#include "pins_config.h"
#include "wifi_locator.h"

static loc_source_t s_last_source = LOC_SOURCE_NONE;
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

const char *location_source_name(loc_source_t source)
{
    switch (source)
    {
        case LOC_SOURCE_GNSS:
            return "gnss";
        case LOC_SOURCE_WIFI:
            return "wifi";
        case LOC_SOURCE_LAST_KNOWN:
            return "last_known";
        case LOC_SOURCE_ONLINE:
            return "online";
        default:
            return "none";
    }
}

typedef struct
{
    bool ok;
    double error_m; // effective error used for the choice
    loc_estimate_t est;
} candidate_t;

void location_engine_get(loc_estimate_t *out)
{
    if (out == NULL)
        return;

    device_state_t s;
    device_state_snapshot(&s);
    int64_t now = device_uptime_ms();
    candidate_t c[LOC_SOURCE_COUNT] = {0};

    // GNSS: a fix within GPS_FIX_STALE_MS. Weak signals (indoors, between
    // buildings) mean reflections that HDOP does not show: trust it less.
    if (device_state_fix_is_fresh(&s, now))
    {
        loc_estimate_t *e = &c[LOC_SOURCE_GNSS].est;
        double acc = s.accuracy_m > 0.0 ? s.accuracy_m : 15.0;
        int snr = s.gnss_known ? s.gnss.snr_avg : -1;
        if (snr >= 0 && snr < LOC_GNSS_WEAK_SNR)
            acc *= 5.0;
        else if (snr >= 0 && snr < LOC_GNSS_FAIR_SNR)
            acc *= 3.0;
        else if (snr >= 0 && snr < LOC_GNSS_GOOD_SNR)
            acc *= 1.5;
        e->source = LOC_SOURCE_GNSS;
        e->fresh = true;
        e->lat = s.latitude;
        e->lon = s.longitude;
        e->age_sec = (int)((now - s.fix_time_ms) / 1000);
        e->accuracy_m = (int)(acc + 0.5);
        e->confidence = (float)fmax(0.3, fmin(0.99, 1.0 - acc / 60.0));
        e->speed_valid = s.speed_valid;
        e->speed_kmh = s.speed_kmh;
        e->course_deg = s.course_deg;
        c[LOC_SOURCE_GNSS].ok = true;
        c[LOC_SOURCE_GNSS].error_m = acc;
    }

    // Wi-Fi: a fresh fingerprint match (device-side database)
    wifi_match_t w;
    if (wifi_locator_get_match(&w, WIFI_SCAN_MAX_AGE_MS))
    {
        loc_estimate_t *e = &c[LOC_SOURCE_WIFI].est;
        e->source = LOC_SOURCE_WIFI;
        e->fresh = true;
        e->lat = w.lat;
        e->lon = w.lon;
        e->age_sec = (int)((now - w.scan_ms) / 1000);
        e->accuracy_m = w.accuracy_m;
        e->confidence = w.confidence;
        e->course_deg = -1.0;
        snprintf(e->place, sizeof(e->place), "%s", w.place);
        e->place_exact = w.exact;
        c[LOC_SOURCE_WIFI].ok = true;
        c[LOC_SOURCE_WIFI].error_m = w.accuracy_m + LOC_WALK_MPS * e->age_sec;
    }

    // Online position from the Wi-Fi scan (or cell): as good as Google's
    // accuracy, growing with the time since a scan last confirmed it.
    net_fix_t nf;
    if (net_locator_get(&nf, NET_LOC_MAX_AGE_MS))
    {
        loc_estimate_t *e = &c[LOC_SOURCE_ONLINE].est;
        int age = (int)((now - nf.seen_ms) / 1000);
        e->source = LOC_SOURCE_ONLINE;
        e->fresh = true;
        e->lat = nf.lat;
        e->lon = nf.lon;
        e->age_sec = age;
        e->accuracy_m = nf.accuracy_m;
        e->confidence = (float)fmax(0.2, fmin(0.9, 1.0 - nf.accuracy_m / 200.0));
        e->course_deg = -1.0;
        c[LOC_SOURCE_ONLINE].ok = true;
        c[LOC_SOURCE_ONLINE].error_m = nf.accuracy_m + LOC_WALK_MPS * age;
    }

    // Last known GNSS position: its error grows while it gets older.
    if (s.has_location)
    {
        loc_estimate_t *e = &c[LOC_SOURCE_LAST_KNOWN].est;
        int age = (int)((now - s.fix_time_ms) / 1000);
        double acc = (s.accuracy_m > 0.0 ? s.accuracy_m : 15.0) + LOC_WALK_MPS * age;
        if (acc > LOC_MAX_LAST_KNOWN_M)
            acc = LOC_MAX_LAST_KNOWN_M;
        e->source = LOC_SOURCE_LAST_KNOWN;
        e->fresh = false;
        e->lat = s.latitude;
        e->lon = s.longitude;
        e->age_sec = age;
        e->accuracy_m = (int)(acc + 0.5);
        e->confidence = 0.2f;
        e->course_deg = -1.0;
        c[LOC_SOURCE_LAST_KNOWN].ok = true;
        c[LOC_SOURCE_LAST_KNOWN].error_m = acc;
    }

    int best = LOC_SOURCE_NONE;
    for (int i = LOC_SOURCE_GNSS; i < LOC_SOURCE_COUNT; i++)
    {
        if (c[i].ok && (best == LOC_SOURCE_NONE || c[i].error_m < c[best].error_m))
            best = i;
    }

    // Hysteresis: stay with the previous source while it is still valid
    // and the winner is not clearly (LOC_SWITCH_RATIO) better.
    portENTER_CRITICAL(&s_mux);
    loc_source_t prev = s_last_source;
    portEXIT_CRITICAL(&s_mux);
    if (best != LOC_SOURCE_NONE && prev != LOC_SOURCE_NONE && (int)prev != best && c[prev].ok &&
        c[best].error_m > c[prev].error_m * LOC_SWITCH_RATIO)
    {
        best = prev;
    }

    if (best == LOC_SOURCE_NONE)
    {
        memset(out, 0, sizeof(*out));
        out->source = LOC_SOURCE_NONE;
        out->course_deg = -1.0;
    }
    else
    {
        *out = c[best].est;
    }

    portENTER_CRITICAL(&s_mux);
    s_last_source = out->source;
    portEXIT_CRITICAL(&s_mux);
}
