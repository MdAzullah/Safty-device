#pragma once

#include <driver/gpio.h>
#include <driver/uart.h>

// Optional local overrides. Keep pins_config.local.h out of version control.
#if defined(__has_include)
#if __has_include("pins_config.local.h")
#include "pins_config.local.h"
#endif
#endif

// =========================================================
// A9G UART
// =========================================================

#define A9G_UART_PORT UART_NUM_2

#define A9G_TX_PIN GPIO_NUM_17
#define A9G_RX_PIN GPIO_NUM_16

// CONFIRMED WITH YOUR HARDWARE TEST
#define A9G_BAUD_RATE 9600

#define A9G_UART_BUF_SIZE 1024

// 1 = run the read-only A9G capability probe on every boot (it otherwise
// runs once per firmware version)
#ifndef A9G_CAPABILITY_PROBE
#define A9G_CAPABILITY_PROBE 0
#endif

// 1 = log every AT command/response at INFO level (debugging)
#ifndef A9G_VERBOSE_AT
#define A9G_VERBOSE_AT 0
#endif

// =========================================================
// GPIO
// =========================================================

#define SOS_BUTTON_PIN GPIO_NUM_4
#define STATUS_LED_PIN GPIO_NUM_2
#define BUZZER_PIN GPIO_NUM_23

// =========================================================
// BUZZER
// =========================================================

// 0 = active buzzer (sounds by itself on DC; patterns are on/off rhythms).
// 1 = passive buzzer / piezo (driven with a PWM tone, so patterns can also
//     change pitch).
#ifndef BUZZER_PASSIVE
#define BUZZER_PASSIVE 0
#endif

// Tone for a passive buzzer when a pattern step does not set its own
#define BUZZER_TONE_HZ 2700

// 1 = no buzzer during SOS (discreet alert); other events still beep.
#ifndef SOS_SILENT
#define SOS_SILENT 0
#endif

// =========================================================
// EMERGENCY CONTACT
// =========================================================

#ifndef PARENT_NUMBER
#define PARENT_NUMBER "0000000000" // Dummy value; set locally in pins_config.local.h
#endif

#ifndef PARENT_NUMBER_2
#define PARENT_NUMBER_2 ""
#endif

// =========================================================
// CLOUD BACKEND & CELLULAR GPRS CONFIGURATION
// =========================================================

// Unique Device ID corresponding to the website
#define DEVICE_ID "beacon-01"
#define DEVICE_NAME "Guardian Beacon"

// Firebase Realtime Database Base URL
#define CLOUD_API_BASE_URL                                                     \
  "https://"                                                                   \
  "safety-device-77b03-default-rtdb.asia-southeast1.firebasedatabase.app"

// =========================================================
// DEVICE SIGN-IN (Firebase Authentication)
// =========================================================

// The device signs in with its own email/password account (create it in
// Firebase Authentication) and sends the ID token with every request, so
// database rules can require it. Set both in pins_config.local.h; empty =
// unauthenticated requests (development rules only). See USER_GUIDE.md §4.
#ifndef DEVICE_AUTH_EMAIL
#define DEVICE_AUTH_EMAIL ""
#endif
#ifndef DEVICE_AUTH_PASSWORD
#define DEVICE_AUTH_PASSWORD ""
#endif

// Public Web API key of the Firebase project (same as website/js/config.js;
// identifies the project, not a secret)
#define FIREBASE_WEB_API_KEY "AIzaSyAIVLPpW6aDHMYEMh7Crwy16RFHuAfrfN8"

// Renew the ID token this long before it expires (tokens last 1 hour)
#define AUTH_REFRESH_MARGIN_MS 300000

// =========================================================
// WI-FI CONFIGURATION (all cloud uploads use ESP32 Wi-Fi)
// =========================================================

#ifndef WIFI_SSID
#define WIFI_SSID ""
#endif
#ifndef WIFI_PASS
#define WIFI_PASS ""
#endif

// 1 = Wi-Fi modem sleep (saves power, adds latency). 0 = lowest latency,
// recommended while the device runs from USB/mains power.
#ifndef WIFI_POWER_SAVE
#define WIFI_POWER_SAVE 0
#endif

// NTP server used for real timestamps (history keys)
#define SNTP_SERVER "pool.ntp.org"

// =========================================================
// FIRMWARE IDENTITY
// =========================================================

#define FIRMWARE_VERSION "1.7.0"

// =========================================================
// TIMING
// =========================================================

// Device heartbeat to /live. Sent whenever Wi-Fi is up, independent of
// GPS fix, SIM, or modem state, at an interval that adapts to the device's
// situation (reported as heartbeatSec; the website marks the device Stale
// after ~2 missed heartbeats and Offline after ~3):
#define CLOUD_INTERVAL_MOVING_MS 2000       // moving, or SOS active
#define CLOUD_INTERVAL_STILL_MS 15000       // not moving
#define CLOUD_INTERVAL_SAFE_ZONE_MS 30000   // not moving, inside a safe zone
#define CLOUD_INTERVAL_LOW_BATTERY_MS 60000 // not moving, battery low
// Wi-Fi scan interval with a low battery (otherwise WIFI_SCAN_NO_FIX_MS /
// WIFI_SCAN_FIX_MS). Scans stay frequent when still: recording a place
// needs several scans, and a match must stay fresh.
#define WIFI_SCAN_LOW_BATTERY_MS 120000
// Upload at once (whatever the interval) when the position moved this far
// since the last upload
#define CLOUD_UPLOAD_DISTANCE_M 15.0
// Considered moving at or above this receiver speed
#define MOTION_SPEED_KMH 3.0

// /history gets a point when the device moved CLOUD_HISTORY_MIN_DISTANCE_M
// (at most every CLOUD_HISTORY_MIN_INTERVAL_MS), or every
// CLOUD_HISTORY_STILL_MS while it stays put
#define CLOUD_HISTORY_MIN_DISTANCE_M 10.0
#define CLOUD_HISTORY_MIN_INTERVAL_MS 5000
#define CLOUD_HISTORY_STILL_MS 300000

// Retry interval for an SOS alert that could not be delivered
#define CLOUD_SOS_RETRY_MS 3000

// HTTPS request timeout
#define CLOUD_HTTP_TIMEOUT_MS 8000

// Restart the device when Wi-Fi is up but nothing has uploaded for this long
#define CLOUD_STALL_RESTART_MS 600000

// Wi-Fi reconnect back-off after a disconnect (doubles up to the maximum)
#define WIFI_RECONNECT_MIN_BACKOFF_MS 1000
// Kept short so the device reports again within seconds of the network
// returning; an ESP32 reconnect attempt is cheap.
#define WIFI_RECONNECT_MAX_BACKOFF_MS 5000

// Associated to the access point but no IP address after this long -> retry
#define WIFI_DHCP_TIMEOUT_MS 15000

// Task watchdog for the cloud and modem tasks (device restarts if one hangs)
#define TASK_WDT_TIMEOUT_MS 60000

// SOS button: must be held LOW continuously this long to trigger.
// Short taps and electrical noise are ignored.
#ifndef SOS_LONG_PRESS_MS
#define SOS_LONG_PRESS_MS 1000
#endif

// Cool-down after an SOS sequence before the button is accepted again
#define SOS_DEBOUNCE_MS 4000

// GNSS runs as a continuous 1 Hz NMEA stream (AT+GPSRD=1, the A9G's
// fastest rate). With no NMEA for GPS_STREAM_STALE_MS the stream is
// restarted; after GPS_STREAM_MAX_RESTARTS failures the firmware polls
// AT+LOCATION every GPS_PERIODIC_UPDATE_MS instead.
#define GPS_STREAM_STALE_MS 5000
#define GPS_STREAM_MAX_RESTARTS 3
#define GPS_PERIODIC_UPDATE_MS 5000

// A fix older than this is reported as "searching" (last known location kept)
#define GPS_FIX_STALE_MS 30000

// Movement below this between fixes is treated as GPS jitter (speed 0)
#define GPS_JITTER_DISTANCE_M 8.0

// Speed: below GPS_STILL_KMH, or when the filtered position stayed within
// GPS_STILL_RADIUS_M for GPS_STILL_WINDOW_MS, the device is still (0 km/h)
#define GPS_STILL_KMH 2.0
#define GPS_STILL_RADIUS_M 6.0
#define GPS_STILL_WINDOW_MS 10000

// Fixes with worse HDOP are shown live but not added to the history trail
#define GPS_MAX_HDOP_FOR_TRAIL 5.0

// GGA epochs worse than this, or with fewer satellites, are discarded
// (the previous good position is kept instead of a poor one)
#define GPS_MAX_HDOP_ACCEPT 8.0
#define GPS_MIN_SATELLITES 4

// Horizontal error per unit of HDOP (m); a typical consumer GNSS value
#define GPS_UERE_M 4.0

// Smoothing: the position filter assumes the device may drift this fast
// while it reports no speed (m/s); faster movement follows the GPS speed
#define GPS_FILTER_MIN_SPEED_MPS 0.5

// A fix implying a faster jump from the previous fresh fix is rejected
#define GPS_MAX_PLAUSIBLE_KMH 250.0

// Cellular status (SIM, registration, signal) refresh
#define MODEM_STATUS_POLL_MS 30000

// Battery/supply voltage refresh (readings are median-filtered, so a few
// samples a minute keep the level steady during GSM transmit dips)
#define BATTERY_POLL_MS 20000

// Low-battery reminder beep at or below these levels while not charging,
// repeated every *_REMIND_MS; re-armed above BATTERY_LOW_PCT + 3
#ifndef BATTERY_LOW_PCT
#define BATTERY_LOW_PCT 20
#endif
#define BATTERY_CRITICAL_PCT 10
#define BATTERY_LOW_REMIND_MS 300000
#define BATTERY_CRITICAL_REMIND_MS 120000

// Re-initialize the A9G after this many consecutive unanswered commands
#define MODEM_MAX_SILENT_COMMANDS 3

// Delay between A9G re-initialization attempts while it is not responding
#define MODEM_REINIT_INTERVAL_MS 10000

// A fix this recent is used for the SOS SMS without waiting for a new one
// (the modem task refreshes GPS every GPS_PERIODIC_UPDATE_MS).
#define SOS_FRESH_FIX_MS 15000

// Without a recent fix, wait at most this long for one before sending the
// SMS with the last known location (or none) and calling.
#define SOS_GPS_FIRST_WINDOW_MS 4000

// 1 = dial the guardian first and send the SMS after the call.
// 0 = SMS to the first guardian, call, then SMS to the second guardian.
#ifndef SOS_CALL_FIRST
#define SOS_CALL_FIRST 0
#endif

// Call status (AT+CLCC) polling interval during an SOS call
#define SOS_CALL_POLL_MS 1000

// Unanswered call is hung up after this long (then the next guardian is tried)
#define SOS_CALL_RING_TIMEOUT_MS 45000

// An answered SOS call is ended by the device after this long
#define SOS_CALL_MAX_MS 600000

// If the A9G does not report call status, keep SOS mode this long after dialing
#define SOS_CALL_FALLBACK_HOLD_MS 25000

// Time between SOS GPS attempts
#define GPS_POLL_INTERVAL_MS 2000

// Normal GPS AT command timeout
#define AT_DEFAULT_TIMEOUT_MS 3000

// SMS maximum timeout
#define SMS_SEND_TIMEOUT_MS 20000

// =========================================================
// GEOFENCE (safe zones set on the dashboard)
// =========================================================

// 1 = the device downloads safe zones from devices/<id>/geofences, reports
// inside/outside in /live and alerts the guardian when it leaves them.
#ifndef GEOFENCE_ENABLED
#define GEOFENCE_ENABLED 1
#endif

#define GEOFENCE_MAX_ZONES 8

// Corners per polygon zone (the dashboard enforces the same limit)
#define GEOFENCE_MAX_POINTS 16

// Zone list refresh interval
#define GEOFENCE_REFRESH_MS 60000

// Must be this far outside every zone (plus GPS uncertainty) to count as left
#define GEOFENCE_EXIT_MARGIN_M 20.0

// Consecutive outside fixes needed before an exit alert (filters GPS jumps)
#define GEOFENCE_EXIT_CONFIRM_FIXES 5

// 1 = SMS the first guardian when the device leaves / returns to the zones
#ifndef GEOFENCE_SMS
#define GEOFENCE_SMS 1
#endif

// At most one exit SMS per this period
#define GEOFENCE_SMS_COOLDOWN_MS 600000

// 1 = also beep on the device when it leaves the zones
#ifndef GEOFENCE_BUZZER
#define GEOFENCE_BUZZER 0
#endif

// =========================================================
// WI-FI POSITIONING (indoor, fingerprinting; see wifi_locator.h)
// =========================================================

// Scan nearby access points this often: without a fresh GNSS fix (likely
// indoors) / with one. Each scan pauses the Wi-Fi link for ~1 s. Never
// during SOS.
#define WIFI_SCAN_NO_FIX_MS 15000
#define WIFI_SCAN_FIX_MS 20000
// Access points uploaded with the heartbeat (strongest first)
#define WIFI_SCAN_UPLOAD_APS 12
// A scan older than this no longer gives a position (covers a 20 s scan
// interval plus a 30-60 s upload interval)
#define WIFI_SCAN_MAX_AGE_MS 150000

// WKNN matching (keep in sync with website/js/services/wifiLocator.js)
#define WIFI_FP_MISSING_DBM -100.0     // RSSI assumed for an access point not heard
#define WIFI_FP_UNEXPECTED_DBM -75     // stronger unknown APs count against a reference
#define WIFI_FP_MIN_COMMON 2           // access points shared with a reference
#define WIFI_FP_MIN_OVERLAP 0.4f       // share of the reference's APs heard
#define WIFI_FP_K 3                    // nearest references averaged
#define WIFI_FP_GOOD_DB 6.0f           // RSSI distance treated as a perfect match
#define WIFI_FP_SPAN_DB 18.0f          // distance over which confidence falls to 0
#define WIFI_FP_EXACT_CONFIDENCE 0.70f // "At <place>"
#define WIFI_FP_EXACT_MIN_COMMON 3
#define WIFI_FP_NEAR_CONFIDENCE 0.40f  // "Near <place>"; below: no estimate
// Access point weight (mean - WEAK) / SPAN, clamped to [MIN, 1]: weak APs
// that come and go between scans barely affect the score
#define WIFI_FP_WEAK_DBM -95.0f
#define WIFI_FP_WEIGHT_SPAN_DB 35.0f
#define WIFI_FP_MIN_WEIGHT 0.15f
// The last two scans are merged when this close together
#define WIFI_FP_MERGE_WINDOW_MS 45000

// =========================================================
// ONLINE POSITIONING (net_locator.c, Google Geolocation API)
// =========================================================

// Without a fresh GNSS fix and without a recognised Wi-Fi place, the
// device sends its Wi-Fi scan (or, with too few usable access points, the
// serving cell) to the Google Geolocation API over Wi-Fi. Put a key that is
// restricted to the Geolocation API, with a daily quota, in
// pins_config.local.h; empty = online positioning off.
#ifndef GEOLOCATION_API_KEY
#define GEOLOCATION_API_KEY ""
#endif
#define NET_LOC_URL "https://www.googleapis.com/geolocation/v1/geolocate?key="
// At most one request this often; a scan that still hears most of the
// access points of the last answer keeps that answer current instead
// (re-asked after NET_LOC_REFRESH_MS at the same place)
#define NET_LOC_MIN_INTERVAL_MS 60000
#define NET_LOC_REFRESH_MS 1800000
#define NET_LOC_SAME_PLACE_SHARE 0.5f
// Google needs at least 2 access points; the strongest are sent
#define NET_LOC_MIN_APS 2
#define NET_LOC_MAX_APS 10
// Serving cell as a fallback when the Wi-Fi scan is not usable (km-level)
#ifndef NET_LOC_USE_CELL
#define NET_LOC_USE_CELL 1
#endif
// Hard cap on requests per 24 h of uptime (quota and cost protection)
#ifndef NET_LOC_MAX_PER_DAY
#define NET_LOC_MAX_PER_DAY 300
#endif
// Wait after "no position known here" / transport or server errors /
// a rejected key or exceeded quota
#define NET_LOC_NOT_FOUND_BACKOFF_MS 300000
#define NET_LOC_ERROR_BACKOFF_MS 300000
#define NET_LOC_DENIED_BACKOFF_MS 3600000
// An answer stays usable this long after the last scan that confirmed it
#define NET_LOC_MAX_AGE_MS WIFI_SCAN_MAX_AGE_MS
// Answers less precise than this are ignored
#define NET_LOC_MAX_ACCURACY_M 5000

// =========================================================
// LOCATION ENGINE (location_engine.c)
// =========================================================

// Walking speed used to grow the error of positions that are not current
#define LOC_WALK_MPS 1.4
// A last known position never claims better than this... and is capped here
#define LOC_MAX_LAST_KNOWN_M 5000.0
// Switch source only when the new one's error is below this share of the
// current one's (prevents flipping between sources)
#define LOC_SWITCH_RATIO 0.7

// HDOP-based accuracy ignores reflections, which dominate indoors and near
// buildings. GNSS error is multiplied when the satellite signal is weak:
// mean C/N0 of the 4 strongest below these levels (dB-Hz) -> x1.5 / x3 / x5
#define LOC_GNSS_GOOD_SNR 35
#define LOC_GNSS_FAIR_SNR 30
#define LOC_GNSS_WEAK_SNR 25

// Serving-cell information (AT+CCED) refresh, for future network positioning
#define CELL_INFO_POLL_MS 60000

// Allow A9G to boot
#define BOOT_SETTLE_DELAY_MS 3000
