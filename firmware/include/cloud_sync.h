#pragma once

#include <stdbool.h>

// =========================================================
// Cloud sync — ESP32 Wi-Fi + Firebase Realtime Database (HTTPS REST)
//
// Runs in its own task. Other tasks never perform network I/O; they update
// device_state or post SOS events here, which never block. The heartbeat to
// /live is sent on a fixed interval whatever the GPS/SIM/modem state is.
// =========================================================

typedef enum
{
    SOS_LOCATION_NONE = 0,
    SOS_LOCATION_LAST_KNOWN,
    SOS_LOCATION_CURRENT
} sos_location_source_t;

typedef enum
{
    SOS_CALL_NONE = 0,       // not dialed yet
    SOS_CALL_DIALING,
    SOS_CALL_RINGING,
    SOS_CALL_ANSWERED,
    SOS_CALL_ENDED,          // answered, then ended
    SOS_CALL_NO_ANSWER,      // rang out, rejected or busy
    SOS_CALL_FAILED,         // dialing was rejected / modem unavailable
    SOS_CALL_UNCONFIRMED     // dialed; the modem does not report call status
} sos_call_state_t;

// Progress of the SOS sequence, published as it happens.
typedef struct
{
    bool completed;                  // sequence finished
    sos_location_source_t source;
    double lat;
    double lon;
    bool sms_sent;
    bool call_started;
    sos_call_state_t call_state;
    bool call_answered;              // any guardian answered
    int call_duration_sec;           // answered time, -1 unknown
    int guardian;                    // guardian being / last called (1, 2), 0 none
    char call_end_reason[48];        // network's release cause (AT+CEER), "" unknown
} sos_report_t;

// Initialize Wi-Fi and start the cloud task. Call once from app_main.
void cloud_sync_start(void);

// SOS pressed: publish an active alert as soon as possible (last known
// location if any). Non-blocking; retried until delivered.
void cloud_sync_sos_triggered(void);

// SOS progress (SMS, call ringing/answered/ended) and final result. The
// latest report wins if several are waiting. Never re-activates an alert
// the guardian already acknowledged.
void cloud_sync_sos_update(const sos_report_t *report);

// True when the last successful upload is recent.
bool cloud_sync_is_healthy(void);
