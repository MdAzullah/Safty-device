#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "wifi_locator.h"

// =========================================================
// Net locator — online position from Wi-Fi / cell (Google Geolocation API)
//
// Indoors GNSS sees no satellites, and the fingerprint database only knows
// places a guardian recorded. For everywhere else the cloud task sends the
// Wi-Fi scan (or the serving cell) to the Geolocation API over Wi-Fi. This
// module decides when a request is worth its cost, builds the body, parses
// the answer and keeps the result for the location engine. The HTTPS call
// itself is made by the cloud task (cloud_sync.c).
//
// A request is made only when the scan differs from the one behind the
// current answer (fewer than NET_LOC_SAME_PLACE_SHARE of its access points
// still heard), at most every NET_LOC_MIN_INTERVAL_MS and
// NET_LOC_MAX_PER_DAY per 24 h, with back-off after errors.
// =========================================================

typedef struct
{
    bool valid;
    double lat;
    double lon;
    int accuracy_m;
    bool via_wifi;      // false: serving cell only (km-level)
    int aps;            // access points sent
    int64_t queried_ms; // uptime of the request
    int64_t seen_ms;    // last scan that still heard the same access points
} net_fix_t;

typedef struct
{
    uint32_t requests;
    uint32_t ok;
    uint32_t not_found;
    uint32_t failed;
    int last_status;    // HTTP status of the last request, -1 transport error, 0 none
    bool limited;       // daily cap reached in the current 24 h window
} net_stats_t;

// True when GEOLOCATION_API_KEY is set.
bool net_locator_enabled(void);

// After a Wi-Fi scan without a fresh GNSS fix. Keeps the current answer
// alive when the scan is from the same place; returns true when a request
// is due, with its JSON body in `out`. mcc <= 0 means no cell information.
bool net_locator_prepare(const wifi_obs_t *scan, int count,
                         int mcc, int mnc, int lac, int cid,
                         int64_t now, char *out, size_t size);

// The answer to the request prepared last (status -1 = transport error).
void net_locator_result(int status, const char *reply, int64_t now);

// Current answer if a scan confirmed it within max_age_ms.
bool net_locator_get(net_fix_t *out, int64_t max_age_ms);

void net_locator_stats(net_stats_t *out);
