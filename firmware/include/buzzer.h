#pragma once

// =========================================================
// Buzzer — non-blocking sound patterns
//
// Patterns play in their own task, so callers (including the SOS task)
// never wait for a sound to finish. A repeating pattern plays until it is
// replaced or stopped. SOS patterns outrank status patterns: a status beep
// never interrupts an SOS sound.
// =========================================================

typedef enum
{
    BUZZER_BOOT = 0,         // 1 short: system ready
    BUZZER_ONLINE,           // 2 quick rising chirps: first upload after (re)connecting
    BUZZER_WIFI_LOST,        // 1 long: Wi-Fi connection lost
    BUZZER_GPS_FIX,          // 3 short: first GPS fix since boot
    BUZZER_MODEM_ERROR,      // 2 long: A9G not responding
    BUZZER_GEOFENCE_EXIT,    // 2 double chirps: left the safe zones
    BUZZER_LOW_BATTERY,      // "beep-beep-beeeep", falling: battery at or below BATTERY_LOW_PCT
    BUZZER_SOS_ALERTING,     // long confirm, then "beep-beep ... pause" until the call is answered
    BUZZER_CALL_ANSWERED,    // 1 confirmation beep, then silence so the guardian can listen
    BUZZER_CALL_ENDED,       // 3 falling beeps: call finished after being answered
    BUZZER_CALL_FAILED,      // 3 slow long beeps: nobody answered / call failed
    BUZZER_PATTERN_COUNT
} buzzer_pattern_t;

// Configure the buzzer output and start the buzzer task. Call once.
void buzzer_init(void);

// Start a pattern. Never blocks; ignored when a higher-priority pattern is
// playing, or for SOS patterns when SOS_SILENT is set.
void buzzer_play(buzzer_pattern_t pattern);

// Silence the buzzer and cancel any pattern.
void buzzer_stop(void);
