#pragma once

#include <stdbool.h>
#include <stdint.h>

// =========================================================
// Shared device state
// Each subsystem (modem, GPS, cellular, battery, Wi-Fi) updates only its
// own fields, so a failure in one never blocks the others from being
// reported. All access is mutex protected; readers take a snapshot copy.
// =========================================================

// Per-system satellites (order of a9g_gnss_system_t: GPS, BeiDou, GLONASS,
// Galileo, other) and signal strength from the last NMEA read.
#define GNSS_SYSTEMS 5

typedef struct
{
    int used[GNSS_SYSTEMS];
    int view[GNSS_SYSTEMS];
    int tracked;                // satellites with a signal
    int snr_avg;                // dB-Hz, mean of the 4 strongest; -1 none
    int snr_max;                // dB-Hz; -1 none
} gnss_detail_t;

typedef struct
{
    // A9G modem link
    bool modem_responding;
    bool gps_enabled;

    // GPS
    bool has_location;          // a fix has been received since boot
    double latitude;            // last known position
    double longitude;
    int64_t fix_time_ms;        // uptime when the last fix was received
    uint32_t fix_seq;           // increments on every new fix
    double speed_kmh;           // from NMEA, or derived from consecutive fixes
    bool speed_valid;
    double course_deg;          // -1 unknown
    int satellites;             // satellites used, -1 unknown
    int sats_in_view;           // satellites in view (all constellations), -1 unknown
    int fix_dim;                // 2 or 3 (2D/3D fix), 0 unknown
    double hdop;                // horizontal dilution of precision, -1 unknown
    double accuracy_m;          // estimated horizontal error of the filtered position, -1 unknown
    gnss_detail_t gnss;         // valid when gnss_known
    bool gnss_known;

    // Cellular
    bool sim_ready;
    char sim_status[24];        // modem's SIM answer, e.g. "READY", "SIM PIN"
    bool gsm_registered;
    int gsm_csq;                // 0-31, -1 unknown
    int cell_mcc;               // serving cell (AT+CCED), 0 unknown
    int cell_mnc;
    int cell_lac;
    int cell_cid;

    // Supply / battery
    int battery_pct;            // filtered, from voltage when reported; -1 unknown
    int battery_mv;             // filtered voltage; -1 unknown
    int battery_modem_pct;      // A9G's own estimate (diagnostics); -1 unknown
    int battery_external;       // 1 external power/charging, 0 on battery, -1 unknown
    bool battery_absent;        // modem reports no battery
    bool battery_low;           // at or below BATTERY_LOW_PCT and not charging

    // Network
    bool wifi_connected;
    int wifi_rssi;              // dBm, 0 unknown

    // Cloud
    int64_t last_cloud_ok_ms;   // uptime of last successful upload, 0 never

    // Emergency
    bool sos_active;

    // Diagnostics
    uint32_t boot_count;
    const char *reset_reason;
} device_state_t;

// Optional extra data accompanying a fix; negative values mean unknown.
typedef struct
{
    double speed_kmh;
    double course_deg;
    int satellites;
    int sats_in_view;
    int fix_dim;
    double hdop;
} gps_fix_extra_t;

void device_state_init(void);

// Copy the full state atomically.
void device_state_snapshot(device_state_t *out);

// Record a new GPS fix; updates position, fix time/sequence, speed and
// quality. `extra` may be NULL. The stored position is filtered: while the
// device is still, fixes are averaged by their accuracy (GPS wander is
// removed); when it moves, the filter follows the receiver's speed. Returns
// false when the fix is rejected as an implausible jump.
bool device_state_record_fix(double lat, double lon, const gps_fix_extra_t *extra);

// Per-system satellites and signal strength (every NMEA read).
void device_state_set_gnss(const gnss_detail_t *gnss);

// Satellites/HDOP while searching (no fix).
void device_state_set_gps_quality(int satellites, int sats_in_view, double hdop);

// True when a fix exists and is younger than GPS_FIX_STALE_MS.
bool device_state_fix_is_fresh(const device_state_t *state, int64_t now_ms);

void device_state_set_modem(bool responding);
void device_state_set_gps_enabled(bool enabled);
void device_state_set_cellular(bool sim_ready, const char *sim_status, bool registered, int csq);
// Filtered battery reading (see battery.c); pass -1 for unknown values.
void device_state_set_cell(int mcc, int mnc, int lac, int cid);
void device_state_set_battery(int pct, int mv, int modem_pct, int external, bool absent, bool low);
void device_state_set_wifi(bool connected, int rssi);
void device_state_mark_cloud_ok(void);
void device_state_set_sos_active(bool active);
void device_state_set_boot_info(uint32_t boot_count, const char *reset_reason);

int64_t device_uptime_ms(void);

// Great-circle distance in metres.
double device_distance_m(double lat1, double lon1, double lat2, double lon2);
