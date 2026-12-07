#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "freertos/FreeRTOS.h"

// =========================================================
// A9G Module driver
// ESP32 UART2 <-> AI-Thinker A9G
// =========================================================

typedef enum
{
    A9G_GPS_FIX = 0,       // valid coordinates returned
    A9G_GPS_NO_FIX,        // modem answered, no fix yet
    A9G_GPS_NO_RESPONSE    // modem did not answer
} a9g_gps_result_t;

// Install UART (first call only) and verify the AT link.
// Does not require a SIM. Safe to call again to recover the modem.
bool a9g_init(void);

bool a9g_enable_gps(void);

// Logs the GNSS mode (AT+GPSMD?) and selects GPS + BeiDou if the module
// reports GPS only. Modules without the command keep their default.
void a9g_gnss_setup(void);

// Logs the module's answers to a fixed list of read-only query/test
// commands (firmware version, GNSS, AGPS, GPRS, cell info, CMUX, baud).
// Nothing is changed on the modem. Used to verify capabilities before a
// feature relies on them; see docs/CAPABILITY_REPORT.md.
void a9g_capability_probe(void);

// Satellite systems, in the order of the per-system arrays below.
typedef enum
{
    A9G_GNSS_GPS = 0,
    A9G_GNSS_BEIDOU,
    A9G_GNSS_GLONASS,
    A9G_GNSS_GALILEO,
    A9G_GNSS_OTHER,
    A9G_GNSS_COUNT
} a9g_gnss_system_t;

// Single quick status queries (no retries)
bool a9g_check_sim(void);

// SIM state from the last a9g_check_sim(): "READY", "SIM PIN",
// "NOT INSERTED", "SIM FAILURE", "NO RESPONSE", ...
const char *a9g_sim_status(void);
bool a9g_check_registration(void);

// SMS text mode + GSM character set. Requires a ready SIM.
bool a9g_setup_sms(void);

// GPS request distinguishing "no fix" from "modem silent"
a9g_gps_result_t a9g_read_gps(double *lat, double *lon, uint32_t timeout_ms);

// Normal GPS request
bool a9g_try_get_gps_location(double *lat, double *lon);

// GPS request with a custom timeout.
// Used by SOS so the 10-second deadline is respected.
bool a9g_try_get_gps_location_timeout(double *lat,
                                      double *lon,
                                      uint32_t timeout_ms);

bool a9g_send_sms(const char *number, const char *message);

bool a9g_make_call(const char *number);

void a9g_hangup(void);

typedef enum
{
    A9G_CALL_IDLE = 0,     // no call in progress (ended, rejected, busy)
    A9G_CALL_DIALING,      // outgoing call set up, not ringing yet
    A9G_CALL_RINGING,      // guardian's phone is ringing
    A9G_CALL_ACTIVE,       // answered
    A9G_CALL_UNKNOWN       // modem did not answer or does not support AT+CLCC
} a9g_call_status_t;

// Status of the outgoing voice call via AT+CLCC.
a9g_call_status_t a9g_get_call_status(void);

// Network's reason for the last call release (AT+CEER), e.g. "Normal call
// clearing", "Call barred". Empty when the modem gives none.
void a9g_call_end_reason(char *out, size_t size);

// Last call-related unsolicited message from the modem ("NO CARRIER",
// "BUSY", "+CIEV: ...") with its age; empty when none since boot.
void a9g_last_call_event(char *out, size_t size, uint32_t *age_ms);

// AT+CBC: <bcs>,<bcl>,<voltage>. bcs (3GPP 27.007): 0 running on battery,
// 1 external power (charging), 2 no battery, 3 power fault; -1 unknown.
// pct 0-100 is the modem's own estimate; voltage_mv -1 when not reported.
// Returns false when the modem does not report it (no fake defaults).
bool a9g_get_battery(int *pct, int *voltage_mv, int *bcs);

// Serving cell via AT+CCED=0,1. False when the modem gives none or the
// reply format is not recognised (the raw reply is logged once).
typedef struct
{
    int mcc;
    int mnc;
    int lac;     // location area code
    int cid;     // cell id
} a9g_cell_t;
bool a9g_get_cell(a9g_cell_t *out);

// Raw cell signal quality 0-31 via AT+CSQ; -1 when not detectable.
bool a9g_get_csq(int *csq);

// Consecutive AT commands that received no response at all.
uint32_t a9g_silent_command_count(void);

// One GNSS epoch (one second of NMEA); negative values mean unknown.
// The position comes from GGA when it passes the checks (quality 1/2/4/5,
// >= GPS_MIN_SATELLITES, HDOP <= GPS_MAX_HDOP_ACCEPT); RMC gives speed and
// course, and the position only if no GGA arrived.
typedef struct
{
    unsigned sentences;     // valid (checksummed) sentences received
    bool fix;
    double lat;
    double lon;
    double speed_kmh;
    double course_deg;
    int satellites;         // used in the fix (GGA)
    int sats_in_view;       // all constellations (sum of GSV totals)
    int fix_dim;            // 2 or 3 (GSA), 0 unknown
    double hdop;            // best HDOP among the averaged epochs
    int epochs;             // good GGA epochs averaged
    int rejected;           // GGA epochs with a position that failed the checks
    int gga;                // GGA sentences seen (with or without a position)
    int quality;            // last GGA fix quality (0 none, 1 GPS, 2 DGPS, 6 estimated), -1 none
    int used[A9G_GNSS_COUNT];   // satellites used per system (GSA)
    int view[A9G_GNSS_COUNT];   // satellites in view per system (GSV)
    int tracked;            // satellites with a signal (SNR > 0)
    int snr_avg;            // mean C/N0 of the 4 strongest satellites (dB-Hz), -1 none
    int snr_max;            // strongest C/N0 (dB-Hz), -1 none
    bool rmc_valid;         // an RMC sentence said 'A' (valid) in this window
    char types[64];         // sentence types seen, e.g. "GNGGA GNRMC GPGSV"
    char raw_gga[96];       // last GGA and first GSV as received (diagnostics)
    char raw_gsv[96];
} a9g_nmea_t;

// Continuous GNSS: AT+GPSRD=1 makes the A9G stream NMEA once per second;
// a UART receive task separates it from command replies and publishes one
// parsed epoch per second (RMC/GGA/GSA/GSV).
bool a9g_gnss_stream_start(void);

// True when NMEA arrived within the last within_ms.
bool a9g_gnss_streaming(uint32_t within_ms);

// Copies the latest complete epoch if it is newer than *seq (and updates
// *seq). Never blocks on the modem.
bool a9g_gnss_latest(a9g_nmea_t *out, uint32_t *seq);

// Register the calling task as the background poller. While preemption is
// on, its commands return early so the SOS sequence gets the UART at once.
void a9g_set_background_task(void);
void a9g_preempt_background(bool preempt);

// Thread safety lock for A9G UART bus
void a9g_uart_lock(void);
void a9g_uart_unlock(void);

bool a9g_send_at(const char *command,
                 char *response_buf,
                 size_t buf_size,
                 uint32_t timeout_ms);
