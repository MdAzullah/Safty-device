/* =========================================================
   Guardian Beacon - ESP32 + AI-Thinker A9G
   ESP-IDF Safety Firmware

   ARCHITECTURE
   ---------------------------------------------------------
   Independent tasks, so one failing subsystem never stops
   the others from reporting:

     safety_task  (prio 10) SOS button (long press), SOS sequence, status LED
     buzzer_task  (prio 6)  sound patterns (never blocks its callers)
     cloud_task   (prio 4)  Wi-Fi + Firebase heartbeat/history/SOS/safe zones
     modem_task   (prio 3)  A9G supervision, GPS, SIM/signal, battery,
                            safe-zone checks and their SMS

   The device heartbeat reaches the website while Wi-Fi is up
   (every 2 s moving, 15-60 s still), with or without GPS fix,
   SIM card, or a responding modem. GNSS is a continuous 1 Hz
   NMEA stream separated from AT replies by the A9G driver.

   SOS (fastest path to a human first):
     - Alert is published to the website immediately and the
       buzzer starts the SOS pattern.
     - A GPS fix younger than SOS_FRESH_FIX_MS is used at once;
       otherwise wait up to SOS_GPS_FIRST_WINDOW_MS for one.
     - SMS to the first guardian (current, last known, or no
       location), kept to one SMS segment.
     - CALL the first guardian. Call progress is followed with
       AT+CLCC: ringing -> answered -> ended. An unanswered call
       is hung up after SOS_CALL_RING_TIMEOUT_MS and the second
       guardian is called.
     - SMS to the remaining guardians.
     - The website alert is updated at every step.
     (SOS_CALL_FIRST = 1: call first, all SMS after the call.)

   BUZZER during SOS:
     long beep + repeating "beep-beep" until a guardian answers,
     one beep when answered (then silent so the guardian can
     listen), three falling beeps when the call ends, three slow
     long beeps when nobody answered.

   STATUS LED (outside SOS):
     short blink every 3 s  -> cloud uploads OK
     1 Hz blink             -> no Wi-Fi or uploads failing

   ========================================================= */

#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_task_wdt.h"
#include "esp_timer.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "a9g_module.h"
#include "battery.h"
#include "buzzer.h"
#include "cloud_sync.h"
#include "device_state.h"
#include "geofence.h"
#include "location_engine.h"
#include "pins_config.h"
#include "wifi_locator.h"

static const char *TAG = "SOS";

// =========================================================
// GPS LOCATION STRUCTURE
// =========================================================

typedef struct
{
    double latitude;
    double longitude;

    bool valid;

    int64_t fix_time_ms;

} gps_location_t;

// =========================================================
// SOS STATES
// =========================================================

typedef enum
{
    SOS_STATE_NORMAL = 0,

    SOS_STATE_GPS_WAIT,         // no recent fix: brief wait for one

    SOS_STATE_SMS_FIRST,        // SMS to the first guardian

    SOS_STATE_DIAL,             // call the current guardian

    SOS_STATE_CALL_MONITOR,     // ringing / answered, followed with AT+CLCC

    SOS_STATE_SMS_REST,         // remaining SMS after the call

    SOS_STATE_FINISH

} sos_state_t;

// =========================================================
// GLOBAL STATE
// =========================================================

static gps_location_t sos_current_location = {0};

// Written by safety_task, read by modem_task.
static volatile sos_state_t sos_state =
    SOS_STATE_NORMAL;

static int64_t sos_started_ms = 0;

static int64_t last_sos_gps_attempt_ms = 0;

// Written by modem_task, read by safety_task.
static volatile bool a9g_ready = false;

// Progress published to the website.
static sos_report_t sos_report = {0};

// Guardian being called (1-based).
static int sos_guardian = 0;

static int64_t sos_call_started_ms = 0;
static int64_t sos_call_answered_ms = 0;
static int64_t sos_last_call_poll_ms = 0;
static bool sos_call_answered_now = false;
static bool sos_call_status_supported = false;
static int sos_call_unknown_polls = 0;

// =========================================================
// TIME
// =========================================================

static int64_t now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

// =========================================================
// GUARDIANS
// =========================================================

static int guardian_count(void)
{
    return (strlen(PARENT_NUMBER_2) > 0) ? 2 : 1;
}

static const char *guardian_number(int guardian)
{
    return (guardian == 2) ? PARENT_NUMBER_2 : PARENT_NUMBER;
}

// =========================================================
// LAST KNOWN LOCATION
// =========================================================

static gps_location_t last_known_location(void)
{
    device_state_t state;
    device_state_snapshot(&state);

    gps_location_t location = {
        .latitude = state.latitude,
        .longitude = state.longitude,
        .valid = state.has_location,
        .fix_time_ms = state.fix_time_ms
    };

    return location;
}

// =========================================================
// REQUEST GPS
// =========================================================
//
// IMPORTANT:
// The shared last known location is updated ONLY when
// a VALID GPS response is received.
//
// =========================================================

static bool request_gps_and_save(
    gps_location_t *output,
    uint32_t timeout_ms)
{
    if (!a9g_ready)
        return false;

    double lat = 0.0;
    double lon = 0.0;

    if (!a9g_try_get_gps_location_timeout(
            &lat,
            &lon,
            timeout_ms))
    {
        return false;
    }

    if (!device_state_record_fix(
            lat,
            lon,
            NULL))
    {
        return false;
    }

    // Optional output structure
    if (output != NULL)
    {
        output->latitude =
            lat;

        output->longitude =
            lon;

        output->valid =
            true;

        output->fix_time_ms =
            now_ms();
    }

    return true;
}

// =========================================================
// SOS LOCATION + PROGRESS
// =========================================================

// Picks the best location for the SMS and the website alert.
static void choose_sos_location(void)
{
    gps_location_t last_live_location =
        last_known_location();

    if (sos_current_location.valid)
    {
        sos_report.source = SOS_LOCATION_CURRENT;
        sos_report.lat = sos_current_location.latitude;
        sos_report.lon = sos_current_location.longitude;
    }
    else if (last_live_location.valid)
    {
        sos_report.source = SOS_LOCATION_LAST_KNOWN;
        sos_report.lat = last_live_location.latitude;
        sos_report.lon = last_live_location.longitude;
    }
    else
    {
        sos_report.source = SOS_LOCATION_NONE;
        sos_report.lat = 0.0;
        sos_report.lon = 0.0;
    }
}

static void publish_sos_progress(void)
{
    cloud_sync_sos_update(
        &sos_report
    );
}

// =========================================================
// SOS SMS
// =========================================================
//
// Kept under 160 characters: a single SMS segment is sent
// noticeably faster than a multi-part message.
//
// =========================================================

static int gps_accuracy_m(void);

static void build_sos_message(
    char *out,
    size_t out_size)
{
    const char *next_step =
        SOS_CALL_FIRST ? "Device called you." : "Calling you now.";

    if (sos_report.source == SOS_LOCATION_CURRENT)
    {
        int64_t age_s =
            (now_ms() - sos_current_location.fix_time_ms) / 1000;

        snprintf(
            out,
            out_size,
            "SOS! %s needs help.\n"
            "Live location (GPS +-%dm): https://maps.google.com/?q=%.6f,%.6f\n"
            "Fix %llds ago. %s",
            DEVICE_NAME,
            gps_accuracy_m(),
            sos_report.lat,
            sos_report.lon,
            age_s,
            next_step
        );
    }
    else if (sos_report.source == SOS_LOCATION_LAST_KNOWN)
    {
        int64_t age_s =
            (now_ms() - last_known_location().fix_time_ms) / 1000;

        // Indoors the GNSS fix is old; a Wi-Fi match says where it is now.
        char indoor[40] = "";
        wifi_match_t wifi;
        if (wifi_locator_get_match(&wifi, WIFI_SCAN_MAX_AGE_MS))
        {
            snprintf(indoor, sizeof(indoor), "%s %.14s (Wi-Fi). ",
                     wifi.exact ? "Now at" : "Now near", wifi.place);
        }

        char age[24];

        if (age_s < 120)
            snprintf(age, sizeof(age), "%llds", age_s);
        else
            snprintf(age, sizeof(age), "%lld min", age_s / 60);

        snprintf(
            out,
            out_size,
            "SOS! %s needs help.\n"
            "Last known location (%s old): https://maps.google.com/?q=%.6f,%.6f\n"
            "%s%s",
            DEVICE_NAME,
            age,
            sos_report.lat,
            sos_report.lon,
            indoor,
            next_step
        );
    }
    else
    {
        snprintf(
            out,
            out_size,
            "SOS! %s needs help.\n"
            "Location unavailable (no GPS fix yet).\n"
            "%s",
            DEVICE_NAME,
            next_step
        );
    }
}

// Accuracy of the current GNSS position for the SMS (the location engine
// estimate; 15 m when unknown).
static int gps_accuracy_m(void)
{
    loc_estimate_t est;
    location_engine_get(&est);
    return (est.source == LOC_SOURCE_GNSS && est.accuracy_m > 0) ? est.accuracy_m : 15;
}

static bool send_sos_sms(
    int guardian)
{
    char message[200];

    build_sos_message(
        message,
        sizeof(message)
    );

    ESP_LOGI(
        TAG,
        "Sending SOS SMS to guardian %d (%u chars).",
        guardian,
        (unsigned)strlen(message)
    );

    return a9g_send_sms(
        guardian_number(guardian),
        message
    );
}

// =========================================================
// START SOS
// =========================================================

static void start_sos_sequence(void)
{
    ESP_LOGW(
        TAG,
        "======================================"
    );

    ESP_LOGW(
        TAG,
        "SOS BUTTON PRESSED"
    );

    ESP_LOGW(
        TAG,
        "======================================"
    );

    // Cut short any background modem command so SOS gets the UART now.
    a9g_preempt_background(true);

    // Website alert first: queued for the cloud task, never blocks.
    device_state_set_sos_active(true);

    cloud_sync_sos_triggered();

    gpio_set_level(
        STATUS_LED_PIN,
        1
    );

    buzzer_play(
        BUZZER_SOS_ALERTING
    );

    memset(
        &sos_report,
        0,
        sizeof(sos_report)
    );

    sos_report.call_duration_sec =
        -1;

    sos_guardian =
        1;

    sos_call_answered_now =
        false;

    sos_started_ms =
        now_ms();

    last_sos_gps_attempt_ms =
        0;

    // The modem task keeps the fix fresh; no need to wait for a new one.
    sos_current_location =
        last_known_location();

    sos_current_location.valid =
        sos_current_location.valid &&
        (sos_started_ms - sos_current_location.fix_time_ms) <= SOS_FRESH_FIX_MS;

    if (!a9g_ready)
    {
        ESP_LOGE(
            TAG,
            "A9G is not ready. Calling guardian anyway."
        );

        choose_sos_location();

        sos_state =
            SOS_STATE_DIAL;

        return;
    }

    if (SOS_CALL_FIRST)
    {
        choose_sos_location();

        sos_state =
            SOS_STATE_DIAL;
    }
    else if (sos_current_location.valid)
    {
        ESP_LOGI(
            TAG,
            "Recent GPS fix available. Sending SMS now."
        );

        sos_state =
            SOS_STATE_SMS_FIRST;
    }
    else
    {
        ESP_LOGW(
            TAG,
            "No recent GPS fix. Waiting up to %d ms for one.",
            SOS_GPS_FIRST_WINDOW_MS
        );

        sos_state =
            SOS_STATE_GPS_WAIT;
    }
}

// =========================================================
// CALL HANDLING
// =========================================================

// Moves on after a call: the next guardian if nobody answered yet,
// otherwise the remaining SMS.
static void after_call(void)
{
    if (!sos_report.call_answered &&
        sos_guardian < guardian_count())
    {
        sos_guardian++;

        ESP_LOGW(
            TAG,
            "Guardian did not answer. Calling guardian %d.",
            sos_guardian
        );

        sos_state =
            SOS_STATE_DIAL;

        return;
    }

    sos_state =
        SOS_STATE_SMS_REST;
}

static void end_call(
    sos_call_state_t result)
{
    if (sos_call_answered_now)
    {
        sos_report.call_duration_sec =
            (int)((now_ms() - sos_call_answered_ms) / 1000);
    }

    sos_report.call_state =
        result;

    // Why the network released the call (barred, unreachable, no
    // credit...): the key clue when a "ringing" call never reached the phone.
    char event[64];
    uint32_t event_age = 0;

    a9g_call_end_reason(
        sos_report.call_end_reason,
        sizeof(sos_report.call_end_reason)
    );

    a9g_last_call_event(
        event,
        sizeof(event),
        &event_age
    );

    ESP_LOGW(
        TAG,
        "Call end reason (AT+CEER): %s | last modem event: %s (%lu ms ago)",
        sos_report.call_end_reason[0] ? sos_report.call_end_reason : "(none)",
        event[0] ? event : "(none)",
        (unsigned long)event_age
    );

    publish_sos_progress();

    ESP_LOGW(
        TAG,
        "Call to guardian %d finished: %s.",
        sos_guardian,
        result == SOS_CALL_ENDED ? "answered and ended"
        : result == SOS_CALL_NO_ANSWER ? "not answered"
        : result == SOS_CALL_UNCONFIRMED ? "status not reported by modem"
        : "failed"
    );

    if (result == SOS_CALL_ENDED)
    {
        buzzer_play(
            BUZZER_CALL_ENDED
        );
    }

    sos_call_answered_now =
        false;

    after_call();
}

static void monitor_call(
    int64_t current_ms)
{
    if ((current_ms - sos_last_call_poll_ms) < SOS_CALL_POLL_MS)
        return;

    sos_last_call_poll_ms =
        current_ms;

    int64_t elapsed =
        current_ms - sos_call_started_ms;

    a9g_call_status_t status =
        a9g_get_call_status();

    gpio_set_level(
        STATUS_LED_PIN,
        ((current_ms / 500) % 2 == 0) ? 1 : 0
    );

    switch (status)
    {
        case A9G_CALL_ACTIVE:
        {
            sos_call_status_supported =
                true;

            sos_call_unknown_polls =
                0;

            if (!sos_call_answered_now)
            {
                sos_call_answered_now =
                    true;

                sos_call_answered_ms =
                    current_ms;

                sos_report.call_answered =
                    true;

                sos_report.call_state =
                    SOS_CALL_ANSWERED;

                buzzer_play(
                    BUZZER_CALL_ANSWERED
                );

                publish_sos_progress();

                ESP_LOGW(
                    TAG,
                    "GUARDIAN %d ANSWERED after %lld ms.",
                    sos_guardian,
                    elapsed
                );
            }
            else if ((current_ms - sos_call_answered_ms) >= SOS_CALL_MAX_MS)
            {
                a9g_hangup();

                end_call(
                    SOS_CALL_ENDED
                );
            }

            break;
        }

        case A9G_CALL_DIALING:
        case A9G_CALL_RINGING:
        {
            sos_call_status_supported =
                true;

            sos_call_unknown_polls =
                0;

            if (status == A9G_CALL_RINGING &&
                sos_report.call_state != SOS_CALL_RINGING)
            {
                sos_report.call_state =
                    SOS_CALL_RINGING;

                publish_sos_progress();

                ESP_LOGI(
                    TAG,
                    "Guardian %d phone is ringing.",
                    sos_guardian
                );
            }

            if (elapsed >= SOS_CALL_RING_TIMEOUT_MS)
            {
                a9g_hangup();

                end_call(
                    SOS_CALL_NO_ANSWER
                );
            }

            break;
        }

        case A9G_CALL_IDLE:
        {
            // Right after ATD some modems list no call for a moment.
            if (!sos_call_status_supported &&
                elapsed < 3000)
            {
                break;
            }

            end_call(
                sos_call_answered_now ? SOS_CALL_ENDED : SOS_CALL_NO_ANSWER
            );

            break;
        }

        default:
        {
            // No answer to AT+CLCC: fall back to a fixed hold, or give up
            // after repeated silence on a modem that did report status.
            sos_call_unknown_polls++;

            if ((!sos_call_status_supported && elapsed >= SOS_CALL_FALLBACK_HOLD_MS) ||
                sos_call_unknown_polls >= 10)
            {
                end_call(
                    sos_call_answered_now ? SOS_CALL_ENDED : SOS_CALL_UNCONFIRMED
                );
            }

            break;
        }
    }
}

// =========================================================
// SOS STATE MACHINE
// =========================================================

static void handle_sos_state_machine(void)
{
    if (sos_state ==
        SOS_STATE_NORMAL)
    {
        return;
    }

    int64_t current_ms =
        now_ms();

    switch (sos_state)
    {
        // =================================================
        // WAIT FOR FRESH GPS (only without a recent fix)
        // =================================================

        case SOS_STATE_GPS_WAIT:
        {
            int64_t remaining_ms =
                SOS_GPS_FIRST_WINDOW_MS -
                (current_ms - sos_started_ms);

            if (remaining_ms <= 0)
            {
                ESP_LOGW(
                    TAG,
                    "No GPS fix within %d ms. Using last known location.",
                    SOS_GPS_FIRST_WINDOW_MS
                );

                sos_state =
                    SOS_STATE_SMS_FIRST;

                break;
            }

            bool should_try =
                (last_sos_gps_attempt_ms == 0) ||
                ((current_ms -
                  last_sos_gps_attempt_ms) >=
                 GPS_POLL_INTERVAL_MS);

            if (!should_try)
                break;

            last_sos_gps_attempt_ms =
                current_ms;

            // Never allow the GPS command itself to run
            // beyond the SOS window.
            uint32_t gps_timeout =
                (remaining_ms >
                 3000)
                    ? 3000
                    : (uint32_t)remaining_ms;

            if (request_gps_and_save(
                    &sos_current_location,
                    gps_timeout))
            {
                ESP_LOGI(
                    TAG,
                    "CURRENT GPS LOCATION FOUND."
                );

                sos_state =
                    SOS_STATE_SMS_FIRST;
            }

            break;
        }

        // =================================================
        // SMS TO THE FIRST GUARDIAN
        // =================================================

        case SOS_STATE_SMS_FIRST:
        {
            choose_sos_location();

            sos_report.sms_sent =
                send_sos_sms(
                    1
                );

            publish_sos_progress();

            // Call ALWAYS follows
            sos_state =
                SOS_STATE_DIAL;

            break;
        }

        // =================================================
        // EMERGENCY CALL
        // =================================================

        case SOS_STATE_DIAL:
        {
            ESP_LOGW(
                TAG,
                "CALLING GUARDIAN %d (%lld ms after SOS)",
                sos_guardian,
                current_ms - sos_started_ms
            );

            sos_report.guardian =
                sos_guardian;

            sos_report.call_state =
                SOS_CALL_DIALING;

            publish_sos_progress();

            if (a9g_make_call(
                    guardian_number(sos_guardian)))
            {
                sos_report.call_started =
                    true;

                sos_call_started_ms =
                    now_ms();

                sos_last_call_poll_ms =
                    sos_call_started_ms;

                sos_call_status_supported =
                    false;

                sos_call_unknown_polls =
                    0;

                sos_call_answered_now =
                    false;

                sos_state =
                    SOS_STATE_CALL_MONITOR;
            }
            else
            {
                ESP_LOGE(
                    TAG,
                    "EMERGENCY CALL FAILED."
                );

                end_call(
                    SOS_CALL_FAILED
                );
            }

            break;
        }

        case SOS_STATE_CALL_MONITOR:
        {
            monitor_call(
                current_ms
            );

            break;
        }

        // =================================================
        // REMAINING SMS
        // =================================================

        case SOS_STATE_SMS_REST:
        {
            if (a9g_ready)
            {
                int first =
                    SOS_CALL_FIRST ? 1 : 2;

                bool all_ok =
                    SOS_CALL_FIRST ? true : sos_report.sms_sent;

                for (int g = first; g <= guardian_count(); g++)
                {
                    all_ok =
                        send_sos_sms(g) && all_ok;
                }

                sos_report.sms_sent =
                    all_ok;
            }

            sos_state =
                SOS_STATE_FINISH;

            break;
        }

        // =================================================
        // DONE
        // =================================================

        case SOS_STATE_FINISH:
        {
            sos_report.completed =
                true;

            publish_sos_progress();

            // An answered call already played its "ended" pattern.
            if (!sos_report.call_answered)
            {
                buzzer_play(
                    sos_report.call_state == SOS_CALL_UNCONFIRMED
                        ? BUZZER_CALL_ENDED
                        : BUZZER_CALL_FAILED
                );
            }

            gpio_set_level(
                STATUS_LED_PIN,
                0
            );

            ESP_LOGW(
                TAG,
                "======================================"
            );

            ESP_LOGW(
                TAG,
                "SOS SEQUENCE COMPLETE (%lld ms): SMS %s, call %s",
                current_ms - sos_started_ms,
                sos_report.sms_sent ? "sent" : "not sent",
                sos_report.call_answered ? "answered" : "not answered"
            );

            ESP_LOGW(
                TAG,
                "======================================"
            );

            // Return to normal operation
            device_state_set_sos_active(false);

            a9g_preempt_background(false);

            sos_state =
                SOS_STATE_NORMAL;

            sos_started_ms =
                0;

            last_sos_gps_attempt_ms =
                0;

            break;
        }

        default:
        {
            sos_state =
                SOS_STATE_NORMAL;

            break;
        }
    }
}

// =========================================================
// SOS BUTTON
// =========================================================

// The button must stay LOW (active) continuously for SOS_LONG_PRESS_MS.
// Any HIGH sample restarts the timer, so short taps, contact bounce and
// noise spikes never trigger an emergency. One trigger per press.

static void handle_sos_button(void)
{
    static int64_t pressed_since_ms = 0;
    static bool press_handled = false;
    static int64_t last_trigger_ms = 0;

    int64_t current_ms =
        now_ms();

    // Active LOW
    if (gpio_get_level(
            SOS_BUTTON_PIN) != 0)
    {
        pressed_since_ms = 0;
        press_handled = false;
        return;
    }

    if (pressed_since_ms == 0)
    {
        pressed_since_ms =
            current_ms;
        return;
    }

    // Minimum of 80 ms even if the long press is configured shorter
    int64_t hold_required =
        (SOS_LONG_PRESS_MS > 80) ? SOS_LONG_PRESS_MS : 80;

    if (press_handled ||
        (current_ms - pressed_since_ms) < hold_required)
    {
        return;
    }

    press_handled =
        true;

    if (sos_state != SOS_STATE_NORMAL)
    {
        ESP_LOGW(
            TAG,
            "SOS already running. Button ignored."
        );

        return;
    }

    if (last_trigger_ms != 0 &&
        (current_ms - last_trigger_ms) <= SOS_DEBOUNCE_MS)
    {
        return;
    }

    last_trigger_ms =
        current_ms;

    start_sos_sequence();
}

// =========================================================
// GPIO SETUP
// =========================================================

static void gpio_setup(void)
{
    // ---------------------------------------------
    // SOS button
    // ---------------------------------------------

    gpio_config_t button_cfg =
    {
        .pin_bit_mask =
            1ULL << SOS_BUTTON_PIN,

        .mode =
            GPIO_MODE_INPUT,

        .pull_up_en =
            GPIO_PULLUP_ENABLE,

        .pull_down_en =
            GPIO_PULLDOWN_DISABLE,

        .intr_type =
            GPIO_INTR_DISABLE
    };

    ESP_ERROR_CHECK(
        gpio_config(
            &button_cfg
        )
    );

    // ---------------------------------------------
    // LED (the buzzer is set up by buzzer_init)
    // ---------------------------------------------

    gpio_config_t output_cfg =
    {
        .pin_bit_mask =
            1ULL << STATUS_LED_PIN,

        .mode =
            GPIO_MODE_OUTPUT,

        .pull_up_en =
            GPIO_PULLUP_DISABLE,

        .pull_down_en =
            GPIO_PULLDOWN_DISABLE,

        .intr_type =
            GPIO_INTR_DISABLE
    };

    ESP_ERROR_CHECK(
        gpio_config(
            &output_cfg
        )
    );

    gpio_set_level(
        STATUS_LED_PIN,
        0
    );
}

// =========================================================
// STATUS LED (only outside an SOS sequence)
// =========================================================

static void update_status_led(void)
{
    int64_t t = now_ms();

    bool on = cloud_sync_is_healthy()
                  ? (t % 3000) < 80
                  : (t % 1000) < 500;

    gpio_set_level(
        STATUS_LED_PIN,
        on ? 1 : 0
    );
}

// =========================================================
// MAIN HIGH-PRIORITY SAFETY TASK
// Handles SOS button and emergency state machine
// =========================================================

static void safety_task(
    void *arg)
{
    (void)arg;

    while (1)
    {
        // SOS button
        handle_sos_button();

        // SOS state machine
        handle_sos_state_machine();

        if (sos_state == SOS_STATE_NORMAL)
        {
            update_status_led();
        }

        // Fast loop for instantaneous button/SOS timing (<50ms)
        vTaskDelay(
            pdMS_TO_TICKS(50)
        );
    }
}

// =========================================================
// MODEM TASK
// Supervises the A9G and polls each subsystem on its own
// schedule. A failure in one (no GPS fix, no SIM) never
// stops the others; a silent modem is re-initialized.
// =========================================================

static void modem_bring_up(void)
{
    a9g_ready =
        true;

    device_state_set_modem(true);

    bool gps_ok =
        a9g_enable_gps();

    if (gps_ok)
    {
        a9g_gnss_setup();
    }

    // Once per firmware version (NVS): verify what this A9G supports.
    static bool probed = false;
    if (!probed)
    {
        probed = true;
        nvs_handle_t nvs;
        char done[16] = "";
        size_t len = sizeof(done);
        if (nvs_open("beacon", NVS_READWRITE, &nvs) == ESP_OK)
        {
            nvs_get_str(nvs, "probed_fw", done, &len);
            if (strcmp(done, FIRMWARE_VERSION) != 0 || A9G_CAPABILITY_PROBE)
            {
                a9g_capability_probe();
                nvs_set_str(nvs, "probed_fw", FIRMWARE_VERSION);
                nvs_commit(nvs);
            }
            nvs_close(nvs);
        }
    }

    device_state_set_gps_enabled(gps_ok);

    if (gps_ok)
    {
        a9g_gnss_stream_start();
    }

    ESP_LOGI(
        TAG,
        "A9G ready. GPS %s.",
        gps_ok ? "enabled" : "enable failed (will retry)"
    );
}

// Every new background fix: first-fix beep and the safe-zone check (runs
// without Wi-Fi, so leaving home is noticed after home Wi-Fi is gone).
static void on_background_fix(
    double lat,
    double lon,
    double hdop)
{
    static bool first_fix_announced = false;

    if (!first_fix_announced)
    {
        first_fix_announced = true;

        buzzer_play(
            BUZZER_GPS_FIX
        );
    }

#if GEOFENCE_ENABLED
    if (hdop > GPS_MAX_HDOP_FOR_TRAIL)
        return;

    geofence_event_t event =
        geofence_evaluate(
            lat,
            lon,
            hdop
        );

#if GEOFENCE_BUZZER
    if (event == GEOFENCE_EVENT_EXIT)
    {
        buzzer_play(
            BUZZER_GEOFENCE_EXIT
        );
    }
#else
    (void)event;
#endif
#else
    (void)lat;
    (void)lon;
    (void)hdop;
#endif
}

#if GEOFENCE_ENABLED && GEOFENCE_SMS
// Sends a waiting safe-zone SMS once the SIM is registered. Cut short (and
// retried later) whenever SOS needs the modem.
static void send_pending_geofence_sms(void)
{
    static int attempts = 0;
    static int64_t last_attempt_ms = 0;

    char text[160];

    if (!geofence_peek_sms(text, sizeof(text)))
    {
        attempts = 0;
        return;
    }

    device_state_t state;
    device_state_snapshot(&state);

    if (!state.sim_ready || !state.gsm_registered)
        return;

    int64_t current_ms =
        now_ms();

    if (last_attempt_ms != 0 &&
        (current_ms - last_attempt_ms) < 30000)
    {
        return;
    }

    last_attempt_ms =
        current_ms;

    if (a9g_send_sms(PARENT_NUMBER, text))
    {
        ESP_LOGI(TAG, "Safe-zone SMS sent.");
        geofence_sms_done();
        attempts = 0;
    }
    else if (sos_state != SOS_STATE_NORMAL)
    {
        // Interrupted by SOS; does not count as a failure.
    }
    else if (++attempts >= 3)
    {
        ESP_LOGE(TAG, "Safe-zone SMS failed 3 times; giving up.");
        geofence_sms_done();
        attempts = 0;
    }
}
#endif

// Consumes the 1 Hz GNSS epochs from the A9G driver (no UART access), and
// supervises the stream. uart_allowed = false during SOS: only epochs are
// consumed, no modem commands are sent.
static void poll_gps(bool uart_allowed)
{
    static a9g_gps_result_t last_result = A9G_GPS_FIX;
    static int64_t last_searching_log_ms = 0;
    static uint32_t epoch_seq = 0;
    static int64_t last_restart_ms = 0;
    static int64_t last_location_poll_ms = 0;
    static int restarts = 0;

    device_state_t state;
    device_state_snapshot(&state);

    if (uart_allowed && !state.gps_enabled)
    {
        device_state_set_gps_enabled(a9g_enable_gps());
    }

    // Prefer the NMEA stream (receiver speed, course, satellites, HDOP);
    // fall back to AT+LOCATION if this A9G firmware does not provide it.
    static bool nmea_available = true;
    static bool nmea_logged = false;

    a9g_gps_result_t result = A9G_GPS_NO_RESPONSE;

    if (nmea_available)
    {
        a9g_nmea_t nmea;

        if (!a9g_gnss_latest(&nmea, &epoch_seq))
        {
            // Between epochs, or the stream stopped: restart it when stale.
            int64_t t = now_ms();
            if (uart_allowed && !a9g_gnss_streaming(GPS_STREAM_STALE_MS) &&
                (last_restart_ms == 0 || t - last_restart_ms >= GPS_STREAM_STALE_MS))
            {
                last_restart_ms = t;
                if (++restarts > GPS_STREAM_MAX_RESTARTS)
                {
                    nmea_available = false;
                    ESP_LOGW(TAG, "GPS: no NMEA from A9G; using AT+LOCATION instead.");
                }
                else
                {
                    a9g_gnss_stream_start();
                }
            }
            if (nmea_available)
                return;
        }
        else
        {
            restarts = 0;
            gnss_detail_t gnss = {
                .tracked = nmea.tracked,
                .snr_avg = nmea.snr_avg,
                .snr_max = nmea.snr_max
            };
            for (int i = 0; i < GNSS_SYSTEMS && i < A9G_GNSS_COUNT; i++)
            {
                gnss.used[i] = nmea.used[i];
                gnss.view[i] = nmea.view[i];
            }
            device_state_set_gnss(&gnss);

            if (!nmea_logged)
            {
                ESP_LOGI(TAG, "GPS: using the 1 Hz NMEA stream (speed, satellites, accuracy). Sentences: %s", nmea.types);
                nmea_logged = true;
            }

            if (nmea.fix)
            {
                gps_fix_extra_t extra = {
                    .speed_kmh = nmea.speed_kmh,
                    .course_deg = nmea.course_deg,
                    .satellites = nmea.satellites,
                    .sats_in_view = nmea.sats_in_view,
                    .fix_dim = nmea.fix_dim,
                    .hdop = nmea.hdop
                };

                if (device_state_record_fix(nmea.lat, nmea.lon, &extra))
                {
                    on_background_fix(nmea.lat, nmea.lon, nmea.hdop);
                }
                result = A9G_GPS_FIX;
            }
            else
            {
                device_state_set_gps_quality(nmea.satellites, nmea.sats_in_view, nmea.hdop);
                result = A9G_GPS_NO_FIX;

                // Why there is no fix: no satellites yet, or fixes rejected
                // by the quality checks (pins_config.h GPS_* limits).
                static int64_t last_detail_ms = 0;
                int64_t t = now_ms();
                if (last_detail_ms == 0 || (t - last_detail_ms) >= 30000)
                {
                    last_detail_ms = t;
                    ESP_LOGI(TAG, "GPS no fix: %d GGA (quality %d), %d used / %d in view "
                                  "(GPS %d, BeiDou %d, GLONASS %d), signal %d dB-Hz avg / %d max on %d sats, "
                                  "HDOP %.1f, %d rejected, RMC %s",
                             nmea.gga, nmea.quality, nmea.satellites, nmea.sats_in_view,
                             nmea.view[A9G_GNSS_GPS], nmea.view[A9G_GNSS_BEIDOU], nmea.view[A9G_GNSS_GLONASS],
                             nmea.snr_avg, nmea.snr_max, nmea.tracked, nmea.hdop,
                             nmea.rejected, nmea.rmc_valid ? "valid" : "not valid");
                    ESP_LOGI(TAG, "GPS raw: %s | %s", nmea.raw_gga, nmea.raw_gsv);
                }
            }
        }
    }

    if (!nmea_available)
    {
        int64_t t = now_ms();
        if (!uart_allowed ||
            (last_location_poll_ms != 0 && t - last_location_poll_ms < GPS_PERIODIC_UPDATE_MS))
        {
            return;
        }
        last_location_poll_ms = t;

        double lat = 0.0;
        double lon = 0.0;

        result =
            a9g_read_gps(
                &lat,
                &lon,
                AT_DEFAULT_TIMEOUT_MS
            );

        if (result == A9G_GPS_FIX &&
            device_state_record_fix(lat, lon, NULL))
        {
            on_background_fix(lat, lon, -1.0);
        }
    }

    if (result == A9G_GPS_NO_FIX)
    {
        int64_t current_ms = now_ms();

        if (last_result != A9G_GPS_NO_FIX ||
            (current_ms - last_searching_log_ms) >= 60000)
        {
            last_searching_log_ms = current_ms;

            ESP_LOGW(
                TAG,
                "GPS searching for satellites (no fix yet). Antenna needs open sky."
            );
        }
    }

    last_result = result;
}

static void poll_cellular(void)
{
    static bool last_sim = false;
    static bool last_registered = false;
    static bool first_poll = true;
    static bool sms_configured = false;

    bool sim =
        a9g_check_sim();

    bool registered =
        sim && a9g_check_registration();

    int csq = -1;

    if (!a9g_get_csq(&csq))
    {
        csq = -1;
    }

    if (sim && !sms_configured)
    {
        sms_configured =
            a9g_setup_sms();
    }
    else if (!sim)
    {
        sms_configured =
            false;
    }

    if (first_poll || sim != last_sim || registered != last_registered)
    {
        ESP_LOGI(
            TAG,
            "Cellular: SIM %s (%s), network %s, CSQ %d",
            sim ? "ready" : "NOT ready - SMS/call unavailable",
            a9g_sim_status(),
            registered ? "registered" : "not registered",
            csq
        );
    }

    first_poll = false;
    last_sim = sim;
    last_registered = registered;

    device_state_set_cellular(sim, a9g_sim_status(), registered, csq);

    // Serving cell, for network positioning later (one query a minute).
    static int64_t last_cell_ms = 0;
    int64_t t = now_ms();
    if (registered && (last_cell_ms == 0 || t - last_cell_ms >= CELL_INFO_POLL_MS))
    {
        last_cell_ms = t;
        a9g_cell_t cell;
        if (a9g_get_cell(&cell))
            device_state_set_cell(cell.mcc, cell.mnc, cell.lac, cell.cid);
    }
}

static void poll_battery(void)
{
    int pct = -1;
    int mv = -1;
    int bcs = -1;

    bool ok =
        a9g_get_battery(
            &pct,
            &mv,
            &bcs
        );

    battery_update(
        ok,
        pct,
        mv,
        bcs
    );

    if (battery_reminder_due(now_ms()))
    {
        buzzer_play(
            BUZZER_LOW_BATTERY
        );
    }
}

static void modem_task(
    void *arg)
{
    (void)arg;

    int64_t last_cellular_ms = 0;
    int64_t last_battery_ms = 0;
    bool announced = false;
    bool error_announced = false;

    a9g_set_background_task();

    esp_task_wdt_add(NULL);

    while (1)
    {
        esp_task_wdt_reset();

        // -----------------------------------------
        // Bring up / recover the modem
        // -----------------------------------------

        if (!a9g_ready)
        {
            if (!a9g_init())
            {
                device_state_set_modem(false);

                if (!error_announced)
                {
                    error_announced = true;

                    buzzer_play(
                        BUZZER_MODEM_ERROR
                    );
                }

                ESP_LOGE(
                    TAG,
                    "A9G not responding. GPS/SMS/CALL unavailable; retrying in %d s.",
                    MODEM_REINIT_INTERVAL_MS / 1000
                );

                esp_task_wdt_reset();

                vTaskDelay(
                    pdMS_TO_TICKS(MODEM_REINIT_INTERVAL_MS)
                );

                continue;
            }

            modem_bring_up();

            error_announced = false;

            last_cellular_ms = 0;
            last_battery_ms = 0;

            if (!announced)
            {
                announced = true;

                ESP_LOGI(
                    TAG,
                    "System ready. Press SOS to start emergency sequence."
                );

                buzzer_play(
                    BUZZER_BOOT
                );
            }
        }

        // -----------------------------------------
        // Leave the UART to the SOS sequence
        // -----------------------------------------

        if (sos_state != SOS_STATE_NORMAL)
        {
            // Fresh fixes keep arriving for the SOS location; no commands.
            poll_gps(false);

            vTaskDelay(
                pdMS_TO_TICKS(200)
            );

            continue;
        }

        int64_t current_ms =
            now_ms();

        // GNSS epochs every pass (no UART unless the stream needs a restart);
        // then one modem query per pass keeps each UART hold short.
        poll_gps(true);

        if (last_cellular_ms == 0 ||
                 (current_ms - last_cellular_ms) >= MODEM_STATUS_POLL_MS)
        {
            last_cellular_ms = current_ms;
            poll_cellular();
        }
        else if (last_battery_ms == 0 ||
                 (current_ms - last_battery_ms) >= BATTERY_POLL_MS)
        {
            last_battery_ms = current_ms;
            poll_battery();
        }

#if GEOFENCE_ENABLED && GEOFENCE_SMS
        send_pending_geofence_sms();
#endif

        // -----------------------------------------
        // Detect a modem that stopped answering
        // -----------------------------------------

        if (a9g_silent_command_count() >= MODEM_MAX_SILENT_COMMANDS)
        {
            ESP_LOGE(
                TAG,
                "A9G stopped responding. Re-initializing."
            );

            a9g_ready =
                false;

            device_state_set_modem(false);

            continue;
        }

        vTaskDelay(
            pdMS_TO_TICKS(250)
        );
    }
}

// =========================================================
// NVS + BOOT DIAGNOSTICS
// =========================================================

static const char *reset_reason_name(esp_reset_reason_t reason)
{
    switch (reason)
    {
        case ESP_RST_POWERON:   return "power_on";
        case ESP_RST_EXT:       return "external";
        case ESP_RST_SW:        return "software";
        case ESP_RST_PANIC:     return "panic";
        case ESP_RST_INT_WDT:   return "interrupt_watchdog";
        case ESP_RST_TASK_WDT:  return "task_watchdog";
        case ESP_RST_WDT:       return "watchdog";
        case ESP_RST_DEEPSLEEP: return "deep_sleep";
        case ESP_RST_BROWNOUT:  return "brownout";
        case ESP_RST_SDIO:      return "sdio";
        default:                return "unknown";
    }
}

static void init_nvs_and_boot_info(void)
{
    esp_err_t ret = nvs_flash_init();

    if (ret == ESP_ERR_NVS_NO_FREE_PAGES ||
        ret == ESP_ERR_NVS_NEW_VERSION_FOUND)
    {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }

    ESP_ERROR_CHECK(ret);

    uint32_t boot_count = 0;
    nvs_handle_t nvs;

    if (nvs_open("beacon", NVS_READWRITE, &nvs) == ESP_OK)
    {
        nvs_get_u32(nvs, "boot_count", &boot_count);
        boot_count++;
        nvs_set_u32(nvs, "boot_count", boot_count);
        nvs_commit(nvs);
        nvs_close(nvs);
    }

    const char *reason =
        reset_reason_name(esp_reset_reason());

    device_state_set_boot_info(boot_count, reason);

    ESP_LOGI(
        TAG,
        "Boot #%lu, reset reason: %s",
        (unsigned long)boot_count,
        reason
    );
}

// =========================================================
// APP MAIN
// =========================================================

void app_main(void)
{
    ESP_LOGI(
        TAG,
        "======================================"
    );

    ESP_LOGI(
        TAG,
        "Guardian Beacon %s Booting... (device %s)",
        FIRMWARE_VERSION,
        DEVICE_ID
    );

    ESP_LOGI(
        TAG,
        "======================================"
    );

    gpio_setup();

    buzzer_init();

    device_state_init();

    init_nvs_and_boot_info();

    // Safe zones and Wi-Fi places from the last download (needs NVS)
    geofence_init();
    wifi_locator_init();

    // Cloud and modem tasks subscribe to the task watchdog; a hang longer
    // than TASK_WDT_TIMEOUT_MS restarts the device.
    esp_task_wdt_config_t wdt_config = {
        .timeout_ms = TASK_WDT_TIMEOUT_MS,
        .idle_core_mask = (1 << 0) | (1 << 1),
        .trigger_panic = true
    };

    ESP_ERROR_CHECK(
        esp_task_wdt_reconfigure(&wdt_config)
    );

    // ---------------------------------------------
    // 1. High-Priority Safety Task (Priority 10)
    // Started first so SOS works even while the
    // modem or Wi-Fi are still coming up.
    // ---------------------------------------------
    xTaskCreate(
        safety_task,
        "safety_task",
        4096,
        NULL,
        10,
        NULL
    );

    // ---------------------------------------------
    // 2. Wi-Fi + Cloud Task (Priority 4)
    // ---------------------------------------------
    cloud_sync_start();

    // ---------------------------------------------
    // 3. Modem / Sensor Task (Priority 3)
    // ---------------------------------------------
    xTaskCreate(
        modem_task,
        "modem_task",
        4096,
        NULL,
        3,
        NULL
    );
}
