#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// =========================================================
// Geofence — safe zones set by the guardian on the dashboard
//
// A zone is a circle (centre + radius) or a polygon (3-16 corners).
//
// The cloud task downloads the zones from Firebase (kept in NVS, so they
// survive a reboot without Wi-Fi). The modem task evaluates every new GPS
// fix, so leaving a zone is detected even after the device has left home
// Wi-Fi; the alert SMS goes out over GSM and the Firebase alert is uploaded
// when Wi-Fi is available. The device counts as outside only when it is
// beyond every enabled zone by a margin, for several fixes in a row, so GPS
// jitter at the edge does not raise alerts.
// =========================================================

typedef enum
{
    GEOFENCE_STATE_NONE = 0,     // no enabled zones
    GEOFENCE_STATE_UNKNOWN,      // zones loaded, no usable fix yet
    GEOFENCE_STATE_INSIDE,
    GEOFENCE_STATE_OUTSIDE,
    GEOFENCE_STATE_UNAVAILABLE   // zones could not be read (rules, network)
} geofence_state_t;

typedef enum
{
    GEOFENCE_EVENT_NONE = 0,
    GEOFENCE_EVENT_EXIT,
    GEOFENCE_EVENT_ENTER
} geofence_event_t;

typedef struct
{
    geofence_state_t state;
    char zone[32];               // zone the device is in, or the nearest one
    double distance_m;           // distance outside the nearest zone edge, <0 inside
    int zone_count;
} geofence_status_t;

typedef struct
{
    geofence_event_t event;
    char zone[32];
    double lat;
    double lon;
    double distance_m;
    int64_t at_ms;               // uptime when detected (upload may be later)
} geofence_report_t;

// Restores the last downloaded zones from NVS. Call after nvs_flash_init.
void geofence_init(void);

// Replace the zones with Firebase's JSON for devices/<id>/geofences
// ("null" = no zones). Returns the number of enabled zones, -1 on bad JSON.
int geofence_load_json(const char *json);

// The guardian's rules deny reading the zones; evaluation stops until the
// next successful load.
void geofence_set_unavailable(void);

// Evaluate a fresh fix. hdop <= 0 means unknown accuracy.
geofence_event_t geofence_evaluate(double lat, double lon, double hdop);

void geofence_get_status(geofence_status_t *out);

// Alert SMS waiting for the modem task. Copies it to out and returns true;
// call geofence_sms_done() once it is sent or abandoned.
bool geofence_peek_sms(char *out, size_t size);
void geofence_sms_done(void);

// Exit/enter events waiting for upload to Firebase, oldest first.
bool geofence_peek_report(geofence_report_t *out);
void geofence_report_done(void);

const char *geofence_state_name(geofence_state_t state);
