#pragma once

#include <stdbool.h>
#include <stdint.h>

// =========================================================
// Location engine — one best position from all sources
//
// Candidates: GNSS (fresh fix), Wi-Fi fingerprint match, online position
// (Wi-Fi/cell via the Geolocation API, net_locator.h), last known GNSS
// position. Each has an effective error: its accuracy, plus growth with
// age for positions that are not current (a child can walk ~1.4 m/s).
// The smallest effective error wins; switching needs the new source to be
// clearly better (hysteresis) so the position does not flip between
// sources. Stale positions are never reported as fresh.
// =========================================================

typedef enum
{
    LOC_SOURCE_NONE = 0,
    LOC_SOURCE_GNSS,
    LOC_SOURCE_WIFI,
    LOC_SOURCE_LAST_KNOWN,
    LOC_SOURCE_ONLINE,
    LOC_SOURCE_COUNT
} loc_source_t;

typedef struct
{
    loc_source_t source;
    bool fresh;            // measured within the source's validity window
    double lat;
    double lon;
    int accuracy_m;        // effective (grown with age for last known)
    float confidence;      // 0..1
    int age_sec;           // since the position was measured
    bool speed_valid;
    double speed_kmh;
    double course_deg;     // -1 unknown
    char place[24];        // Wi-Fi place name, "" otherwise
    bool place_exact;
} loc_estimate_t;

void location_engine_get(loc_estimate_t *out);

const char *location_source_name(loc_source_t source);
