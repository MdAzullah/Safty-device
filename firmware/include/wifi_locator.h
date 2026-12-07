#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// =========================================================
// Wi-Fi locator — indoor position from nearby Wi-Fi (fingerprinting)
//
// The cloud task scans nearby access points (BSSID, RSSI, channel) and
// hands the result here. Reference fingerprints ("places") are recorded by
// a guardian on the dashboard at a known position; when the device may
// read them (devices/<id>/places) they are kept in NVS, so recognition also
// works offline. A scan is matched with weighted k-nearest neighbours
// (WKNN) on RSSI; a match is "exact" only above WIFI_FP_EXACT_CONFIDENCE
// with enough common access points, "near" above WIFI_FP_NEAR_CONFIDENCE,
// otherwise rejected. The dashboard runs the same algorithm on the
// uploaded scan (js/services/wifiLocator.js).
// =========================================================

typedef struct
{
    uint8_t bssid[6];
    int8_t rssi;
    uint8_t channel;
    bool no_online;        // SSID ends in "_nomap": owner opted out of online location services
} wifi_obs_t;

typedef struct
{
    bool valid;            // a usable match (exact or near)
    bool exact;            // confident enough to say "At <place>"
    char place[24];
    double lat;
    double lon;
    int accuracy_m;
    float confidence;      // 0..1
    int common;            // access points shared with the best reference
    float distance_db;     // RSSI distance to the best reference
    int64_t scan_ms;       // uptime of the scan it came from
} wifi_match_t;

// Restores the places from NVS. Call after nvs_flash_init.
void wifi_locator_init(void);

// A new scan (strongest first is not required). Matches it against the
// places when any are known.
void wifi_locator_set_scan(const wifi_obs_t *obs, int count);

// Places JSON from Firebase ("null" = none). Returns the number of
// reference points loaded, -1 on bad JSON.
int wifi_locator_load_json(const char *json);

// The places cannot be read (rules); the dashboard still matches.
void wifi_locator_set_unavailable(void);

// Last scan as "bssid/rssi/channel;..." (BSSID as 12 hex digits),
// strongest first, at most WIFI_SCAN_UPLOAD_APS entries. False when there
// is no scan yet.
bool wifi_locator_scan_string(char *out, size_t size, int64_t *age_ms, int *count);

// Copy of the last scan, strongest first; returns the number copied.
int wifi_locator_get_scan(wifi_obs_t *out, int max);

// Latest match if its scan is younger than max_age_ms.
bool wifi_locator_get_match(wifi_match_t *out, int64_t max_age_ms);

// "none", "loaded" or "unavailable" (device-side places database)
const char *wifi_locator_places_state(void);
