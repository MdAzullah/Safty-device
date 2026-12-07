#include "cloud_sync.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#include "esp_crt_bundle.h"
#include "esp_event.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_task_wdt.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "nvs.h"

#include "buzzer.h"
#include "device_state.h"
#include "geofence.h"
#include "location_engine.h"
#include "net_locator.h"
#include "wifi_locator.h"
#include "pins_config.h"

static const char *TAG = "CLOUD";

#define CLOUD_TASK_STACK 8192
#define CLOUD_TASK_PRIORITY 4
#define CLOUD_QUEUE_LEN 8

// =========================================================
// SOS MESSAGES
// =========================================================

typedef enum
{
    SOS_MSG_TRIGGER = 0,
    SOS_MSG_UPDATE
} sos_msg_type_t;

typedef struct
{
    sos_msg_type_t type;
    sos_report_t report;        // SOS_MSG_UPDATE
    sos_location_source_t source;
    double lat;
    double lon;
    char event_id[12];
} sos_msg_t;

typedef struct
{
    bool pending;
    sos_msg_t msg;
} sos_pending_t;

static QueueHandle_t s_queue = NULL;

// =========================================================
// WI-FI STATE
// associated: linked to the access point; connected: has an IP address.
// Reconnects are scheduled by the cloud task with exponential back-off and
// never interrupt an attempt or DHCP that is still in progress.
// =========================================================

static bool s_wifi_configured = false;
static volatile bool s_wifi_associated = false;
static volatile bool s_wifi_connected = false;
static volatile bool s_wifi_connecting = false;
static volatile int64_t s_wifi_assoc_ms = 0;
static volatile int64_t s_wifi_next_attempt_ms = 0;
static volatile uint32_t s_wifi_backoff_ms = WIFI_RECONNECT_MIN_BACKOFF_MS;
static volatile uint32_t s_wifi_reconnects = 0;

// Wi-Fi channel remembered in NVS: connecting on a known channel skips the
// all-channel scan. Cleared when the access point is not found there.
static uint8_t s_cached_channel = 0;
static volatile bool s_clear_cached_channel = false;

// Connection timing, reported in diag (milliseconds)
static int64_t s_boot_online_ms = -1;   // boot -> first upload
static int64_t s_link_online_ms = -1;   // Wi-Fi link -> first upload, last connection

static esp_http_client_handle_t s_http = NULL;

// Response body of a GET (safe zones, Wi-Fi places); other requests are
// silent.
static char s_response[8192];
static size_t s_response_len = 0;
static bool s_response_overflow = false;

// Upload statistics, reported in /live for diagnostics
static uint32_t s_uploads_ok = 0;
static uint32_t s_uploads_failed = 0;

// HTTP status of the last request (-1 transport error)
static int s_last_status = 0;

// Device sign-in (Firebase Authentication). The refresh token survives
// reboots in NVS; the ID token is renewed before it expires.
static char s_id_token[1400] = "";
static char s_refresh_token[600] = "";
static int64_t s_token_expiry_ms = 0;
static int64_t s_auth_next_try_ms = 0;
static uint32_t s_auth_backoff_ms = 60000;
static bool s_auth_announced = false;

// Current adaptive heartbeat interval (reported as heartbeatSec)
static volatile uint32_t s_interval_ms = CLOUD_INTERVAL_MOVING_MS;

// =========================================================
// JSON BUILDER
// Minimal bounded writer; output is truncated-safe and flagged on overflow.
// Supports one level of nested objects.
// =========================================================

typedef struct
{
    char *buf;
    size_t size;
    size_t len;
    bool first;
    bool ok;
} json_t;

static void json_raw(json_t *j, const char *fmt, ...)
{
    if (!j->ok)
        return;

    va_list args;
    va_start(args, fmt);
    int n = vsnprintf(j->buf + j->len, j->size - j->len, fmt, args);
    va_end(args);

    if (n < 0 || (size_t)n >= j->size - j->len)
    {
        j->ok = false;
        return;
    }
    j->len += (size_t)n;
}

static void json_begin(json_t *j, char *buf, size_t size)
{
    j->buf = buf;
    j->size = size;
    j->len = 0;
    j->first = true;
    j->ok = true;
    json_raw(j, "{");
}

static void json_key(json_t *j, const char *key)
{
    json_raw(j, "%s\"%s\":", j->first ? "" : ",", key);
    j->first = false;
}

static void json_obj_begin(json_t *j, const char *key)
{
    json_key(j, key);
    json_raw(j, "{");
    j->first = true;
}

static void json_obj_end(json_t *j)
{
    json_raw(j, "}");
    j->first = false;
}

static void json_str(json_t *j, const char *key, const char *value)
{
    json_key(j, key);
    json_raw(j, "\"");
    for (const char *p = value; p && *p; ++p)
    {
        if (*p == '"' || *p == '\\')
            json_raw(j, "\\%c", *p);
        else if ((unsigned char)*p >= 0x20)
            json_raw(j, "%c", *p);
    }
    json_raw(j, "\"");
}

static void json_int(json_t *j, const char *key, long long value)
{
    json_key(j, key);
    json_raw(j, "%lld", value);
}

static void json_num(json_t *j, const char *key, double value, int decimals)
{
    json_key(j, key);
    json_raw(j, "%.*f", decimals, value);
}

static void json_bool(json_t *j, const char *key, bool value)
{
    json_key(j, key);
    json_raw(j, value ? "true" : "false");
}

static void json_null(json_t *j, const char *key)
{
    json_key(j, key);
    json_raw(j, "null");
}

static void json_server_time(json_t *j, const char *key)
{
    json_key(j, key);
    json_raw(j, "{\".sv\":\"timestamp\"}");
}

static bool json_end(json_t *j)
{
    json_raw(j, "}");
    return j->ok;
}

// =========================================================
// HELPERS
// =========================================================

static const char *csq_label(int csq)
{
    if (csq < 0 || csq == 99)
        return "Unknown";
    if (csq >= 20)
        return "Excellent";
    if (csq >= 14)
        return "Good";
    if (csq >= 8)
        return "Fair";
    return "Weak";
}

static const char *cellular_label(const device_state_t *s)
{
    if (!s->modem_responding)
        return "Modem offline";
    if (!s->sim_ready)
    {
        if (strncmp(s->sim_status, "SIM PIN", 7) == 0 || strncmp(s->sim_status, "SIM PUK", 7) == 0)
            return "SIM locked";
        // A9G answers "+CPIN:NO SIM"; CME error 10 is mapped to "NOT INSERTED".
        if (strcmp(s->sim_status, "NOT INSERTED") == 0 || strcmp(s->sim_status, "NO SIM") == 0 ||
            s->sim_status[0] == '\0')
            return "No SIM";
        return "SIM error";
    }
    if (!s->gsm_registered)
        return "Searching";
    return csq_label(s->gsm_csq);
}

static const char *sos_call_name(sos_call_state_t state)
{
    switch (state)
    {
        case SOS_CALL_DIALING:
            return "dialing";
        case SOS_CALL_RINGING:
            return "ringing";
        case SOS_CALL_ANSWERED:
            return "answered";
        case SOS_CALL_ENDED:
            return "ended";
        case SOS_CALL_NO_ANSWER:
            return "no_answer";
        case SOS_CALL_FAILED:
            return "failed";
        case SOS_CALL_UNCONFIRMED:
            return "unconfirmed";
        default:
            return "none";
    }
}

static const char *sos_source_name(sos_location_source_t source)
{
    switch (source)
    {
        case SOS_LOCATION_CURRENT:
            return "current";
        case SOS_LOCATION_LAST_KNOWN:
            return "last_known";
        default:
            return "none";
    }
}

// =========================================================
// TIME (SNTP)
// Real time is needed to create chronologically ordered history keys on
// the device; record timestamps themselves always use Firebase server time.
// =========================================================

static bool time_is_synced(void)
{
    return time(NULL) > 1700000000; // after Nov 2023
}

static int64_t epoch_ms(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (int64_t)tv.tv_sec * 1000 + tv.tv_usec / 1000;
}

// Firebase-compatible push ID: 8 time characters + 12 random, so device keys
// sort in time order alongside keys created by POST.
static void make_push_id(char out[21], int64_t now_ms)
{
    static const char chars[] =
        "-0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ_abcdefghijklmnopqrstuvwxyz";

    for (int i = 7; i >= 0; i--)
    {
        out[i] = chars[now_ms % 64];
        now_ms /= 64;
    }
    for (int i = 8; i < 20; i++)
    {
        out[i] = chars[esp_random() % 64];
    }
    out[20] = '\0';
}

// =========================================================
// WI-FI
// =========================================================

static void schedule_reconnect(void)
{
    s_wifi_next_attempt_ms = device_uptime_ms() + s_wifi_backoff_ms;
    s_wifi_backoff_ms = (s_wifi_backoff_ms * 2 > WIFI_RECONNECT_MAX_BACKOFF_MS)
                            ? WIFI_RECONNECT_MAX_BACKOFF_MS
                            : s_wifi_backoff_ms * 2;
}

static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data)
{
    (void)arg;

    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START)
    {
        s_wifi_connecting = true;
        esp_wifi_connect();
    }
    else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_CONNECTED)
    {
        s_wifi_connecting = false;
        s_wifi_associated = true;
        s_wifi_assoc_ms = device_uptime_ms();
    }
    else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED)
    {
        wifi_event_sta_disconnected_t *event = (wifi_event_sta_disconnected_t *)event_data;
        // Common reasons: 15/204 wrong password, 201 SSID not found (or 5 GHz only).
        ESP_LOGW(TAG, "Wi-Fi %s (reason %d). Retrying in %lu ms.",
                 s_wifi_connected ? "disconnected" : "connect failed", event->reason,
                 (unsigned long)s_wifi_backoff_ms);
        if (s_cached_channel != 0 && event->reason == WIFI_REASON_NO_AP_FOUND)
        {
            s_clear_cached_channel = true; // the AP may have changed channel
        }
        s_wifi_connecting = false;
        s_wifi_associated = false;
        s_wifi_connected = false;
        device_state_set_wifi(false, 0);
        schedule_reconnect();
    }
    else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP)
    {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
        ESP_LOGI(TAG, "Wi-Fi connected. IP: " IPSTR, IP2STR(&event->ip_info.ip));
        s_wifi_connected = true;
        s_wifi_backoff_ms = WIFI_RECONNECT_MIN_BACKOFF_MS;
        device_state_set_wifi(true, 0);
    }
    else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_LOST_IP)
    {
        ESP_LOGW(TAG, "Wi-Fi lost its IP address.");
        s_wifi_connected = false;
        s_wifi_assoc_ms = device_uptime_ms(); // DHCP grace period starts now
        device_state_set_wifi(false, 0);
    }
}

static uint8_t wifi_load_channel(void)
{
    nvs_handle_t nvs;
    uint8_t channel = 0;
    if (nvs_open("wifi", NVS_READONLY, &nvs) == ESP_OK)
    {
        nvs_get_u8(nvs, "channel", &channel);
        nvs_close(nvs);
    }
    return (channel >= 1 && channel <= 14) ? channel : 0;
}

static void wifi_save_channel(uint8_t channel)
{
    nvs_handle_t nvs;
    if (nvs_open("wifi", NVS_READWRITE, &nvs) == ESP_OK)
    {
        nvs_set_u8(nvs, "channel", channel);
        nvs_commit(nvs);
        nvs_close(nvs);
    }
}

// After connecting: remember the access point's channel for the next boot.
static void wifi_remember_channel(void)
{
    wifi_ap_record_t ap;
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK && ap.primary != s_cached_channel)
    {
        s_cached_channel = ap.primary;
        wifi_save_channel(ap.primary);
        ESP_LOGI(TAG, "Wi-Fi channel %u remembered for faster connects", ap.primary);
    }
}

static void wifi_init(void)
{
    if (WIFI_SSID[0] == '\0')
    {
        ESP_LOGE(TAG, "WIFI_SSID is empty. Set it in pins_config.local.h; cloud uploads are disabled.");
        return;
    }

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_STA_LOST_IP, &wifi_event_handler, NULL, NULL));

    wifi_config_t wifi_config = {
        .sta = {
            .ssid = WIFI_SSID,
            .password = WIFI_PASS,
            // Open networks have an empty password; otherwise require WPA2+.
            .threshold.authmode = (WIFI_PASS[0] == '\0') ? WIFI_AUTH_OPEN : WIFI_AUTH_WPA2_PSK,
        },
    };

    s_cached_channel = wifi_load_channel();
    wifi_config.sta.channel = s_cached_channel;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_POWER_SAVE ? WIFI_PS_MIN_MODEM : WIFI_PS_NONE));

    // Starts syncing as soon as the network is up; retries automatically.
    esp_sntp_config_t sntp_config = ESP_NETIF_SNTP_DEFAULT_CONFIG(SNTP_SERVER);
    esp_netif_sntp_init(&sntp_config);

    s_wifi_configured = true;
    ESP_LOGI(TAG, "Wi-Fi station started for SSID \"%s\" (power save %s, channel %s)",
             WIFI_SSID, WIFI_POWER_SAVE ? "on" : "off", s_cached_channel ? "cached" : "scan");
}

// Called every loop of the cloud task while there is no IP address.
static void wifi_supervise(int64_t now)
{
    if (s_wifi_associated)
    {
        // Linked but DHCP never completed: drop and retry.
        if (now - s_wifi_assoc_ms > WIFI_DHCP_TIMEOUT_MS)
        {
            ESP_LOGW(TAG, "No IP address after %d s; reconnecting.", WIFI_DHCP_TIMEOUT_MS / 1000);
            s_wifi_assoc_ms = now;
            esp_wifi_disconnect(); // raises DISCONNECTED -> back-off -> retry
        }
        return;
    }

    if (!s_wifi_connecting && now >= s_wifi_next_attempt_ms)
    {
        if (s_clear_cached_channel)
        {
            s_clear_cached_channel = false;
            s_cached_channel = 0;
            wifi_save_channel(0);
            wifi_config_t config;
            if (esp_wifi_get_config(WIFI_IF_STA, &config) == ESP_OK)
            {
                config.sta.channel = 0;
                esp_wifi_set_config(WIFI_IF_STA, &config);
            }
            ESP_LOGW(TAG, "Access point not found on the cached channel; scanning all channels.");
        }

        s_wifi_connecting = true;
        s_wifi_reconnects++;
        if (esp_wifi_connect() != ESP_OK)
        {
            s_wifi_connecting = false;
            schedule_reconnect();
        }
    }
}

static void wifi_refresh_rssi(void)
{
    wifi_ap_record_t ap;
    if (s_wifi_connected && esp_wifi_sta_get_ap_info(&ap) == ESP_OK)
    {
        device_state_set_wifi(true, ap.rssi);
    }
}

// =========================================================
// HTTPS (persistent connection, reused between requests)
// =========================================================

static void http_reset(void)
{
    if (s_http != NULL)
    {
        esp_http_client_cleanup(s_http);
        s_http = NULL;
    }
}

static esp_err_t http_event(esp_http_client_event_t *event)
{
    if (event->event_id == HTTP_EVENT_ON_DATA && event->data_len > 0)
    {
        size_t room = sizeof(s_response) - 1 - s_response_len;
        size_t n = (size_t)event->data_len < room ? (size_t)event->data_len : room;
        if (n < (size_t)event->data_len)
            s_response_overflow = true;
        memcpy(s_response + s_response_len, event->data, n);
        s_response_len += n;
        s_response[s_response_len] = '\0';
    }
    return ESP_OK;
}

static const char *method_name(esp_http_client_method_t method)
{
    switch (method)
    {
        case HTTP_METHOD_GET:
            return "GET";
        case HTTP_METHOD_PUT:
            return "PUT";
        case HTTP_METHOD_POST:
            return "POST";
        case HTTP_METHOD_PATCH:
            return "PATCH";
        default:
            return "REQ";
    }
}

// One attempt. Returns HTTP status, or -1 on a transport error.
static int http_perform(esp_http_client_method_t method, const char *url,
                        const char *body, int64_t *elapsed_ms)
{
    if (s_http == NULL)
    {
        esp_http_client_config_t config = {
            .url = url,
            .timeout_ms = CLOUD_HTTP_TIMEOUT_MS,
            .crt_bundle_attach = esp_crt_bundle_attach,
            .event_handler = http_event,
        };
        s_http = esp_http_client_init(&config);
        if (s_http == NULL)
            return -1;
    }
    else
    {
        esp_http_client_set_url(s_http, url);
    }

    esp_http_client_set_method(s_http, method);
    esp_http_client_set_header(s_http, "Content-Type", "application/json");
    esp_http_client_set_post_field(s_http, body, body ? (int)strlen(body) : 0);

    s_response_len = 0;
    s_response_overflow = false;
    s_response[0] = '\0';

    int64_t started = device_uptime_ms();
    esp_err_t err = esp_http_client_perform(s_http);
    *elapsed_ms = device_uptime_ms() - started;

    if (err != ESP_OK)
    {
        // A 401 without a WWW-Authenticate header surfaces as an error
        // (ESP_ERR_NOT_SUPPORTED) although the server answered; report the
        // status so it is not retried as a broken connection.
        int status = esp_http_client_get_status_code(s_http);
        if (status == 401 || status == 403)
        {
            esp_http_client_close(s_http);
            return status;
        }

        ESP_LOGW(TAG, "%s transport error: %s (%lld ms)",
                 method_name(method), esp_err_to_name(err), *elapsed_ms);
        http_reset();
        return -1;
    }

    return esp_http_client_get_status_code(s_http);
}

// `node` is relative to devices/<id>; NULL addresses the device root.
// Returns true on HTTP 2xx. A transport error (typically a keep-alive
// connection the server already closed) is retried once on a new connection.
static bool cloud_request(esp_http_client_method_t method,
                          const char *node,
                          const char *body)
{
    if (!s_wifi_connected)
        return false;

    static char url[1700];
    // print=silent: Firebase answers 204 without echoing the body.
    // A GET needs the body, so it is never silent.
    bool authed = s_id_token[0] != '\0' && device_uptime_ms() < s_token_expiry_ms;
    int n = snprintf(url, sizeof(url), "%s/devices/%s%s%s.json?%s%s%s",
                     CLOUD_API_BASE_URL, DEVICE_ID, node ? "/" : "", node ? node : "",
                     authed ? "auth=" : "", authed ? s_id_token : "",
                     method == HTTP_METHOD_GET ? "" : (authed ? "&print=silent" : "print=silent"));
    if (n < 0 || (size_t)n >= sizeof(url))
    {
        ESP_LOGE(TAG, "URL too long for node %s", node ? node : "(root)");
        return false;
    }

    const char *label = node ? node : "device";
    int64_t elapsed = 0;
    int status = http_perform(method, url, body, &elapsed);

    if (status < 0 && s_wifi_connected)
    {
        status = http_perform(method, url, body, &elapsed);
    }
    s_last_status = status;

    if (status >= 200 && status < 300)
    {
        ESP_LOGI(TAG, "%s %s -> %d (%lld ms)", method_name(method), label, status, elapsed);
        s_uploads_ok++;
        device_state_mark_cloud_ok();
        return true;
    }

    s_uploads_failed++;

    if ((status == 401 || status == 403) && authed)
    {
        s_token_expiry_ms = 0; // token rejected or expired early: renew it
    }

    if (status == 401 || status == 403)
    {
        ESP_LOGE(TAG, "%s %s -> %d: Firebase rules deny device %s devices/%s",
                 method_name(method), label, status,
                 method == HTTP_METHOD_GET ? "reads of" : "writes to", DEVICE_ID);
    }
    else if (status > 0)
    {
        ESP_LOGW(TAG, "%s %s -> HTTP %d", method_name(method), label, status);
    }
    return false;
}

// =========================================================
// PAYLOADS
// =========================================================

static void add_live_fields(json_t *j, const device_state_t *s, int64_t now)
{
    bool fix_fresh = device_state_fix_is_fresh(s, now);

    json_str(j, "status", "Online");
    json_str(j, "deviceName", DEVICE_NAME);
    json_str(j, "fw", FIRMWARE_VERSION);
    json_int(j, "uptimeSec", now / 1000);
    json_int(j, "heartbeatSec", (s_interval_ms + 999) / 1000);

    // Network
    json_str(j, "network", "Wi-Fi");
    json_int(j, "wifiRssi", s->wifi_rssi);

    // GPS — last known location is always reported; gpsFix says if it is
    // current, `source` how it was obtained (measured now vs remembered).
    json_bool(j, "gpsEnabled", s->gps_enabled);
    json_bool(j, "gpsFix", fix_fresh);
    if (s->has_location)
        json_str(j, "source", fix_fresh ? "gnss" : "last_known");
    json_bool(j, "moving", fix_fresh && s->speed_valid && s->speed_kmh >= MOTION_SPEED_KMH);
    if (s->has_location)
    {
        json_num(j, "lat", s->latitude, 7);
        json_num(j, "lng", s->longitude, 7);
        json_int(j, "fixAgeSec", (now - s->fix_time_ms) / 1000);
    }
    if (fix_fresh && s->speed_valid)
        json_num(j, "speed", s->speed_kmh, 1);
    else
        json_null(j, "speed");
    if (fix_fresh && s->course_deg >= 0.0)
        json_num(j, "course", s->course_deg, 0);
    if (s->satellites >= 0)
        json_int(j, "satellites", s->satellites);
    if (s->sats_in_view >= 0)
        json_int(j, "satsInView", s->sats_in_view);
    if (fix_fresh && s->fix_dim >= 2)
        json_str(j, "fixType", s->fix_dim == 3 ? "3D" : "2D");
    if (s->has_location && s->accuracy_m > 0.0)
        json_int(j, "accuracyM", (long long)(s->accuracy_m + 0.5));

    // Per-system satellites (used/view) and signal strength
    if (s->gnss_known)
    {
        static const char *const names[GNSS_SYSTEMS] = {"gps", "bds", "glo", "gal", "other"};
        char key[16];
        json_obj_begin(j, "gnss");
        for (int i = 0; i < GNSS_SYSTEMS; i++)
        {
            if (s->gnss.view[i] <= 0 && s->gnss.used[i] <= 0)
                continue;
            snprintf(key, sizeof(key), "%sUsed", names[i]);
            json_int(j, key, s->gnss.used[i]);
            snprintf(key, sizeof(key), "%sView", names[i]);
            json_int(j, key, s->gnss.view[i]);
        }
        json_int(j, "tracked", s->gnss.tracked);
        if (s->gnss.snr_avg >= 0)
            json_int(j, "snrAvg", s->gnss.snr_avg);
        if (s->gnss.snr_max >= 0)
            json_int(j, "snrMax", s->gnss.snr_max);
        json_obj_end(j);
    }
    if (s->hdop > 0.0)
        json_num(j, "hdop", s->hdop, 1);

    // Supply
    if (s->battery_pct >= 0)
        json_int(j, "battery", s->battery_pct);
    else
        json_null(j, "battery");
    if (s->battery_mv > 0)
        json_int(j, "batteryMv", s->battery_mv);
    if (s->battery_external >= 0)
        json_bool(j, "charging", s->battery_external == 1);
    if (s->battery_absent)
        json_bool(j, "noBattery", true);
    json_bool(j, "batteryLow", s->battery_low);

    // Cellular
    json_bool(j, "modemOk", s->modem_responding);
    json_bool(j, "simReady", s->sim_ready);
    if (s->sim_status[0] != '\0')
        json_str(j, "simStatus", s->sim_status);
    json_bool(j, "gsmRegistered", s->gsm_registered);
    if (s->gsm_csq >= 0 && s->gsm_csq != 99)
        json_int(j, "gsmCsq", s->gsm_csq);
    json_str(j, "signal", cellular_label(s));

    json_bool(j, "sosActive", s->sos_active);

    // Best position from the location engine: source, accuracy, age and
    // whether it is measured now (fresh) or remembered.
    {
        loc_estimate_t est;
        location_engine_get(&est);
        if (est.source != LOC_SOURCE_NONE)
        {
            json_obj_begin(j, "location");
            json_str(j, "source", location_source_name(est.source));
            json_bool(j, "fresh", est.fresh);
            json_num(j, "lat", est.lat, 7);
            json_num(j, "lng", est.lon, 7);
            json_int(j, "accuracyM", est.accuracy_m);
            json_num(j, "confidence", est.confidence, 2);
            json_int(j, "ageSec", est.age_sec);
            if (est.speed_valid)
                json_num(j, "speed", est.speed_kmh, 1);
            if (est.course_deg >= 0.0)
                json_num(j, "course", est.course_deg, 0);
            if (est.place[0] != '\0')
            {
                json_str(j, "place", est.place);
                json_bool(j, "exact", est.place_exact);
            }
            net_fix_t nf;
            if (est.source == LOC_SOURCE_ONLINE && net_locator_get(&nf, NET_LOC_MAX_AGE_MS))
                json_str(j, "via", nf.via_wifi ? "wifi" : "cell");
            json_obj_end(j);
        }
    }

    // Serving cell (for network positioning; not a position by itself)
    if (s->cell_mcc > 0)
    {
        json_obj_begin(j, "cell");
        json_int(j, "mcc", s->cell_mcc);
        json_int(j, "mnc", s->cell_mnc);
        json_int(j, "lac", s->cell_lac);
        json_int(j, "cid", s->cell_cid);
        json_obj_end(j);
    }

    // Nearby Wi-Fi (for indoor positioning) and the device's own match
    {
        static char scan[WIFI_SCAN_UPLOAD_APS * 24];
        int64_t scan_age = 0;
        int scan_count = 0;
        if (wifi_locator_scan_string(scan, sizeof(scan), &scan_age, &scan_count))
        {
            json_obj_begin(j, "wifi");
            json_str(j, "scan", scan);
            json_int(j, "scanAgeSec", scan_age / 1000);
            json_int(j, "count", scan_count);
            json_str(j, "places", wifi_locator_places_state());
            json_obj_end(j);
        }
        wifi_match_t m;
        if (wifi_locator_get_match(&m, WIFI_SCAN_MAX_AGE_MS))
        {
            json_obj_begin(j, "wifiFix");
            json_str(j, "place", m.place);
            json_num(j, "lat", m.lat, 7);
            json_num(j, "lng", m.lon, 7);
            json_int(j, "accuracyM", m.accuracy_m);
            json_num(j, "confidence", m.confidence, 2);
            json_bool(j, "exact", m.exact);
            json_obj_end(j);
        }
        // Online position (Geolocation API), whichever source is chosen
        net_fix_t nf;
        if (net_locator_get(&nf, NET_LOC_MAX_AGE_MS))
        {
            json_obj_begin(j, "netFix");
            json_num(j, "lat", nf.lat, 7);
            json_num(j, "lng", nf.lon, 7);
            json_int(j, "accuracyM", nf.accuracy_m);
            json_int(j, "ageSec", (now - nf.seen_ms) / 1000);
            json_str(j, "via", nf.via_wifi ? "wifi" : "cell");
            json_int(j, "aps", nf.aps);
            json_obj_end(j);
        }
    }

#if GEOFENCE_ENABLED
    geofence_status_t fence;
    geofence_get_status(&fence);
    json_obj_begin(j, "geofence");
    json_str(j, "state", geofence_state_name(fence.state));
    if ((fence.state == GEOFENCE_STATE_INSIDE || fence.state == GEOFENCE_STATE_OUTSIDE) && fence.zone[0] != '\0')
    {
        json_str(j, "zone", fence.zone);
        if (fence.state == GEOFENCE_STATE_OUTSIDE)
            json_int(j, "distanceM", (long long)fence.distance_m);
    }
    json_obj_end(j);
#endif

    // Diagnostics
    json_obj_begin(j, "diag");
    json_str(j, "resetReason", s->reset_reason ? s->reset_reason : "unknown");
    json_int(j, "bootCount", s->boot_count);
    json_int(j, "heapFree", esp_get_free_heap_size());
    json_int(j, "heapMin", esp_get_minimum_free_heap_size());
    json_int(j, "uploadsOk", s_uploads_ok);
    json_int(j, "uploadsFailed", s_uploads_failed);
    json_int(j, "wifiReconnects", s_wifi_reconnects);
    json_bool(j, "timeSynced", time_is_synced());
    if (s_boot_online_ms >= 0)
        json_int(j, "bootOnlineMs", s_boot_online_ms);
    if (s_link_online_ms >= 0)
        json_int(j, "linkOnlineMs", s_link_online_ms);
    if (s->battery_modem_pct >= 0)
        json_int(j, "batteryModemPct", s->battery_modem_pct);
    if (net_locator_enabled())
    {
        net_stats_t ns;
        net_locator_stats(&ns);
        json_int(j, "netLocRequests", ns.requests);
        json_int(j, "netLocOk", ns.ok);
        json_int(j, "netLocNotFound", ns.not_found);
        json_int(j, "netLocFailed", ns.failed);
        if (ns.last_status != 0)
            json_int(j, "netLocStatus", ns.last_status);
        if (ns.limited)
            json_bool(j, "netLocLimited", true);
    }
    json_obj_end(j);

    json_server_time(j, "timestamp");
}

static void add_history_fields(json_t *j, const device_state_t *s)
{
    json_num(j, "lat", s->latitude, 7);
    json_num(j, "lng", s->longitude, 7);
    if (s->speed_valid)
        json_num(j, "speed", s->speed_kmh, 1);
    if (s->hdop > 0.0)
        json_num(j, "hdop", s->hdop, 1);
    if (s->battery_pct >= 0)
        json_int(j, "battery", s->battery_pct);
    json_server_time(j, "timestamp");
}

// Heartbeat interval for the device's situation: fast while moving or in
// SOS, slow while still (slower inside a safe zone or with a low battery).
static uint32_t choose_interval(const device_state_t *s, int64_t now)
{
    bool fresh = device_state_fix_is_fresh(s, now);
    bool moving = fresh && s->speed_valid && s->speed_kmh >= MOTION_SPEED_KMH;

    if (s->sos_active || moving)
        return CLOUD_INTERVAL_MOVING_MS;
    if (s->battery_low)
        return CLOUD_INTERVAL_LOW_BATTERY_MS;
#if GEOFENCE_ENABLED
    geofence_status_t fence;
    geofence_get_status(&fence);
    if (fence.state == GEOFENCE_STATE_INSIDE)
        return CLOUD_INTERVAL_SAFE_ZONE_MS;
#endif
    return CLOUD_INTERVAL_STILL_MS;
}

// True when the current fix should be appended to /history.
static bool fix_belongs_in_history(const device_state_t *s, int64_t now)
{
    return device_state_fix_is_fresh(s, now) &&
           (s->hdop <= 0.0 || s->hdop <= GPS_MAX_HDOP_FOR_TRAIL);
}

// Heartbeat, optionally with a history entry. With synced time both go in a
// single multi-path PATCH; otherwise live is PUT and history POSTed.
// Returns true when the live record was written; *history_written reports
// the history part.
static bool send_update(const device_state_t *s, bool with_history, bool *history_written)
{
    static char body[3072];
    int64_t now = device_uptime_ms();
    json_t j;

    *history_written = false;

    if (with_history && time_is_synced())
    {
        char key[32] = "history/";
        make_push_id(key + 8, epoch_ms());

        json_begin(&j, body, sizeof(body));
        json_obj_begin(&j, "live");
        add_live_fields(&j, s, now);
        json_obj_end(&j);
        json_obj_begin(&j, key);
        add_history_fields(&j, s);
        json_obj_end(&j);

        if (!json_end(&j))
        {
            ESP_LOGE(TAG, "update payload overflow");
            return false;
        }

        bool ok = cloud_request(HTTP_METHOD_PATCH, NULL, body);
        *history_written = ok;
        return ok;
    }

    json_begin(&j, body, sizeof(body));
    add_live_fields(&j, s, now);
    if (!json_end(&j))
    {
        ESP_LOGE(TAG, "live payload overflow");
        return false;
    }

    bool live_ok = cloud_request(HTTP_METHOD_PUT, "live", body);

    if (with_history)
    {
        json_begin(&j, body, sizeof(body));
        add_history_fields(&j, s);
        if (json_end(&j))
        {
            *history_written = cloud_request(HTTP_METHOD_POST, "history", body);
        }
    }

    return live_ok;
}

static bool send_sos(const sos_msg_t *msg)
{
    char body[512];
    json_t j;
    json_begin(&j, body, sizeof(body));

    if (msg->type == SOS_MSG_TRIGGER)
    {
        // Full replace: a new alert.
        json_bool(&j, "active", true);
        json_str(&j, "eventId", msg->event_id);
        json_str(&j, "deviceName", DEVICE_NAME);
        json_str(&j, "stage", "triggered");
        json_str(&j, "locationSource", sos_source_name(msg->source));
        if (msg->source != SOS_LOCATION_NONE)
        {
            json_num(&j, "lat", msg->lat, 7);
            json_num(&j, "lng", msg->lon, 7);
        }
        json_server_time(&j, "timestamp");
    }
    else
    {
        // Partial update: never touches `active`, so a guardian's
        // acknowledgement is preserved.
        const sos_report_t *r = &msg->report;
        json_str(&j, "stage", r->completed ? "completed" : "in_progress");
        json_str(&j, "locationSource", sos_source_name(r->source));
        if (r->source != SOS_LOCATION_NONE)
        {
            json_num(&j, "lat", r->lat, 7);
            json_num(&j, "lng", r->lon, 7);
        }
        json_bool(&j, "smsSent", r->sms_sent);
        json_bool(&j, "callStarted", r->call_started);
        json_str(&j, "callState", sos_call_name(r->call_state));
        json_bool(&j, "callAnswered", r->call_answered);
        if (r->guardian > 0)
            json_int(&j, "callGuardian", r->guardian);
        if (r->call_duration_sec >= 0)
            json_int(&j, "callDurationSec", r->call_duration_sec);
        if (r->call_end_reason[0] != '\0')
            json_str(&j, "callEndReason", r->call_end_reason);
        json_server_time(&j, "updatedAt");
    }

    if (!json_end(&j))
        return false;

    ESP_LOGW(TAG, "SOS %s: %s", msg->type == SOS_MSG_TRIGGER ? "alert" : "update", body);
    return cloud_request(msg->type == SOS_MSG_TRIGGER ? HTTP_METHOD_PUT : HTTP_METHOD_PATCH,
                         "sos_alert", body);
}

// =========================================================
// DEVICE SIGN-IN
// =========================================================

// Value of "key": "..." in a JSON reply (Firebase Auth answers are flat).
static bool json_string_value(const char *json, const char *key, char *out, size_t size)
{
    char pattern[32];
    snprintf(pattern, sizeof(pattern), "\"%s\"", key);
    const char *p = strstr(json, pattern);
    if (p == NULL)
        return false;
    p = strchr(p + strlen(pattern), ':');
    if (p == NULL)
        return false;
    p++;
    while (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t')
        p++;
    if (*p == '"')
    {
        p++;
        size_t n = 0;
        while (*p && *p != '"' && n < size - 1)
            out[n++] = *p++;
        out[n] = '\0';
        return *p == '"';
    }
    // Numbers (expires_in may be unquoted)
    size_t n = 0;
    while (*p && *p != ',' && *p != '}' && *p != ' ' && n < size - 1)
        out[n++] = *p++;
    out[n] = '\0';
    return n > 0;
}

// One POST to another Google host (sign-in, geolocation) on a short-lived
// client. Returns the HTTP status; the reply is in s_response. The URL
// carries a key, so it is never logged.
static int external_post(const char *url, const char *content_type, const char *body)
{
    esp_http_client_config_t config = {
        .url = url,
        .method = HTTP_METHOD_POST,
        .timeout_ms = CLOUD_HTTP_TIMEOUT_MS,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .event_handler = http_event,
    };
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (client == NULL)
        return -1;
    esp_http_client_set_header(client, "Content-Type", content_type);
    esp_http_client_set_post_field(client, body, (int)strlen(body));
    s_response_len = 0;
    s_response_overflow = false;
    s_response[0] = '\0';
    esp_err_t err = esp_http_client_perform(client);
    int status = (err == ESP_OK) ? esp_http_client_get_status_code(client) : -1;
    if (err != ESP_OK)
        ESP_LOGW(TAG, "External HTTPS request failed: %s", esp_err_to_name(err));
    esp_http_client_cleanup(client);
    return status;
}

static void auth_store_refresh(const char *token)
{
    if (strcmp(token, s_refresh_token) == 0)
        return;
    snprintf(s_refresh_token, sizeof(s_refresh_token), "%s", token);
    nvs_handle_t nvs;
    if (nvs_open("auth", NVS_READWRITE, &nvs) == ESP_OK)
    {
        nvs_set_str(nvs, "refresh", s_refresh_token);
        nvs_commit(nvs);
        nvs_close(nvs);
    }
}

static bool auth_refresh(void)
{
    static char body[700];
    snprintf(body, sizeof(body), "grant_type=refresh_token&refresh_token=%s", s_refresh_token);
    int status = external_post("https://securetoken.googleapis.com/v1/token?key=" FIREBASE_WEB_API_KEY,
                           "application/x-www-form-urlencoded", body);
    char expires[16] = "";
    char refresh[sizeof(s_refresh_token)] = "";
    if (status == 200 && json_string_value(s_response, "id_token", s_id_token, sizeof(s_id_token)) &&
        json_string_value(s_response, "expires_in", expires, sizeof(expires)))
    {
        if (json_string_value(s_response, "refresh_token", refresh, sizeof(refresh)))
            auth_store_refresh(refresh);
        s_token_expiry_ms = device_uptime_ms() + (int64_t)atoi(expires) * 1000;
        return true;
    }
    ESP_LOGW(TAG, "Token refresh failed (HTTP %d); signing in again.", status);
    s_refresh_token[0] = '\0';
    return false;
}

static bool auth_sign_in(void)
{
    static char body[256];
    json_t j;
    json_begin(&j, body, sizeof(body));
    json_str(&j, "email", DEVICE_AUTH_EMAIL);
    json_str(&j, "password", DEVICE_AUTH_PASSWORD);
    json_bool(&j, "returnSecureToken", true);
    if (!json_end(&j))
        return false;

    int status = external_post("https://identitytoolkit.googleapis.com/v1/accounts:signInWithPassword?key=" FIREBASE_WEB_API_KEY,
                           "application/json", body);
    char expires[16] = "";
    char refresh[sizeof(s_refresh_token)] = "";
    if (status == 200 && json_string_value(s_response, "idToken", s_id_token, sizeof(s_id_token)) &&
        json_string_value(s_response, "expiresIn", expires, sizeof(expires)))
    {
        if (json_string_value(s_response, "refreshToken", refresh, sizeof(refresh)))
            auth_store_refresh(refresh);
        s_token_expiry_ms = device_uptime_ms() + (int64_t)atoi(expires) * 1000;
        return true;
    }
    char message[64] = "";
    json_string_value(s_response, "message", message, sizeof(message));
    ESP_LOGE(TAG, "Device sign-in failed (HTTP %d %s). Check DEVICE_AUTH_EMAIL/PASSWORD and that the account exists.",
             status, message);
    return false;
}

// Keeps a valid ID token while sign-in is configured. Cheap when the token
// is still valid; failures retry with back-off (1 -> 10 min) and requests
// continue unauthenticated meanwhile.
static void auth_ensure(int64_t now)
{
    if (DEVICE_AUTH_EMAIL[0] == '\0' || DEVICE_AUTH_PASSWORD[0] == '\0')
        return;
    if (s_id_token[0] != '\0' && now < s_token_expiry_ms - AUTH_REFRESH_MARGIN_MS)
        return;
    if (now < s_auth_next_try_ms)
        return;

    if (s_refresh_token[0] == '\0')
    {
        nvs_handle_t nvs;
        if (nvs_open("auth", NVS_READONLY, &nvs) == ESP_OK)
        {
            size_t len = sizeof(s_refresh_token);
            if (nvs_get_str(nvs, "refresh", s_refresh_token, &len) != ESP_OK)
                s_refresh_token[0] = '\0';
            nvs_close(nvs);
        }
    }

    bool ok = (s_refresh_token[0] != '\0' && auth_refresh()) || auth_sign_in();
    if (ok)
    {
        s_auth_backoff_ms = 60000;
        s_auth_next_try_ms = 0;
        if (!s_auth_announced)
        {
            s_auth_announced = true;
            ESP_LOGI(TAG, "Device signed in to Firebase (token valid %lld s).",
                     (s_token_expiry_ms - device_uptime_ms()) / 1000);
        }
    }
    else
    {
        s_id_token[0] = '\0';
        s_auth_next_try_ms = now + s_auth_backoff_ms;
        s_auth_backoff_ms = (s_auth_backoff_ms * 2 > 600000) ? 600000 : s_auth_backoff_ms * 2;
    }
}

// =========================================================
// GEOFENCE
// =========================================================

#if GEOFENCE_ENABLED
// Downloads the safe zones. A transport error keeps the zones already
// known; only a permission error makes the geofence unavailable.
static void geofence_refresh(void)
{
    static bool denied_logged = false;

    if (!cloud_request(HTTP_METHOD_GET, "geofences", NULL))
    {
        if (s_last_status == 401 || s_last_status == 403)
        {
            geofence_set_unavailable();
            if (!denied_logged)
            {
                denied_logged = true;
                ESP_LOGE(TAG, "Safe zones cannot be read: allow .read on devices/%s/geofences "
                              "(see USER_GUIDE.md section 4)", DEVICE_ID);
            }
        }
        return;
    }

    denied_logged = false;

    if (s_response_overflow || geofence_load_json(s_response) < 0)
    {
        ESP_LOGW(TAG, "Safe zone list could not be parsed (%u bytes%s)",
                 (unsigned)s_response_len, s_response_overflow ? ", too large" : "");
    }
}

static bool send_geofence_report(const geofence_report_t *r)
{
    char body[384];
    json_t j;
    json_begin(&j, body, sizeof(body));

    int64_t ago_sec = (device_uptime_ms() - r->at_ms) / 1000;
    bool exit = r->event == GEOFENCE_EVENT_EXIT;

    if (exit)
    {
        char event_id[12];
        snprintf(event_id, sizeof(event_id), "%08lx", (unsigned long)esp_random());

        json_bool(&j, "active", true);
        json_str(&j, "type", "exit");
        json_str(&j, "eventId", event_id);
        json_str(&j, "deviceName", DEVICE_NAME);
        json_str(&j, "zone", r->zone);
        json_int(&j, "distanceM", (long long)r->distance_m);
        json_num(&j, "lat", r->lat, 7);
        json_num(&j, "lng", r->lon, 7);
        // Detected while offline: the server timestamp is the upload time.
        json_int(&j, "detectedAgoSec", ago_sec);
        json_server_time(&j, "timestamp");
    }
    else
    {
        // Never touches `active`, so an acknowledgement is preserved.
        json_bool(&j, "returned", true);
        json_str(&j, "returnedZone", r->zone);
        json_int(&j, "returnedAgoSec", ago_sec);
        json_server_time(&j, "returnedAt");
    }

    if (!json_end(&j))
        return false;

    if (!cloud_request(exit ? HTTP_METHOD_PUT : HTTP_METHOD_PATCH, "geofence_alert", body))
        return false;

    // Event log for the dashboard; best effort.
    json_begin(&j, body, sizeof(body));
    json_str(&j, "type", exit ? "exit" : "enter");
    json_str(&j, "zone", r->zone);
    json_num(&j, "lat", r->lat, 7);
    json_num(&j, "lng", r->lon, 7);
    json_int(&j, "detectedAgoSec", ago_sec);
    json_server_time(&j, "timestamp");
    if (json_end(&j))
        cloud_request(HTTP_METHOD_POST, "geofence_events", body);

    return true;
}
#endif

// =========================================================
// WI-FI SCAN (indoor positioning)
// =========================================================

// Blocking scan (~1 s: active, 20-60 ms per channel). The station stays
// associated; traffic pauses while the radio is off-channel.
static bool wifi_scan_now(void)
{
    wifi_scan_config_t config = {
        .show_hidden = false,
        .scan_type = WIFI_SCAN_TYPE_ACTIVE,
        .scan_time.active = {.min = 20, .max = 60},
    };

    int64_t started = device_uptime_ms();
    if (esp_wifi_scan_start(&config, true) != ESP_OK)
        return false;

    static wifi_ap_record_t records[20];
    uint16_t n = sizeof(records) / sizeof(records[0]);
    if (esp_wifi_scan_get_ap_records(&n, records) != ESP_OK)
        return false;

    wifi_obs_t obs[20];
    for (uint16_t i = 0; i < n; i++)
    {
        memcpy(obs[i].bssid, records[i].bssid, 6);
        obs[i].rssi = records[i].rssi;
        obs[i].channel = records[i].primary;
        // "_nomap" SSIDs: the owner opted out of online location services
        size_t len = strnlen((const char *)records[i].ssid, sizeof(records[i].ssid));
        obs[i].no_online = len >= 6 && memcmp(records[i].ssid + len - 6, "_nomap", 6) == 0;
    }
    wifi_locator_set_scan(obs, n);
    ESP_LOGI(TAG, "Wi-Fi scan: %u access points in %lld ms", n, device_uptime_ms() - started);
    return true;
}

// Downloads the Wi-Fi places. Without read permission the dashboard still
// matches the uploaded scans.
static void wifi_places_refresh(void)
{
    static bool denied_logged = false;

    if (!cloud_request(HTTP_METHOD_GET, "places", NULL))
    {
        if (s_last_status == 401 || s_last_status == 403)
        {
            wifi_locator_set_unavailable();
            if (!denied_logged)
            {
                denied_logged = true;
                ESP_LOGW(TAG, "Wi-Fi places cannot be read by the device (rules); the dashboard matches instead.");
            }
        }
        return;
    }
    denied_logged = false;
    if (s_response_overflow || wifi_locator_load_json(s_response) < 0)
    {
        ESP_LOGW(TAG, "Wi-Fi places could not be parsed (%u bytes%s)",
                 (unsigned)s_response_len, s_response_overflow ? ", too large" : "");
    }
}

// Online position for a scan made without a GNSS fix (Google Geolocation
// API). Rate limits, reuse at the same place and back-off are in
// net_locator.c: at most one request per minute, ~1-2 s each (new TLS
// connection to another host).
static void net_locate(const device_state_t *s)
{
    if (!net_locator_enabled())
        return;

    static wifi_obs_t scan[20];
    static char body[1024];
    int n = wifi_locator_get_scan(scan, sizeof(scan) / sizeof(scan[0]));
    int64_t started = device_uptime_ms();
    if (!net_locator_prepare(scan, n, s->cell_mcc, s->cell_mnc, s->cell_lac, s->cell_cid,
                             started, body, sizeof(body)))
        return;

    int status = external_post(NET_LOC_URL GEOLOCATION_API_KEY, "application/json", body);
    if (status == 200 && s_response_overflow)
        status = -1;
    ESP_LOGI(TAG, "POST geolocate -> %d (%lld ms)", status, device_uptime_ms() - started);
    net_locator_result(status, s_response, device_uptime_ms());
}

// =========================================================
// CLOUD TASK
// =========================================================

static void cloud_task(void *arg)
{
    (void)arg;

    esp_task_wdt_add(NULL);

    sos_pending_t sos_trigger = {0};
    sos_pending_t sos_update = {0};

    int64_t last_heartbeat_ms = 0;
    int64_t last_history_ms = 0;
    int64_t last_sos_attempt_ms = 0;
    uint32_t last_history_seq = 0;
    int64_t last_fence_refresh_ms = 0;
    int64_t last_fence_attempt_ms = 0;
    double sent_lat = 0.0, sent_lon = 0.0;     // position in the last upload
    bool sent_has_location = false;
    int64_t last_scan_ms = 0;
    int64_t last_places_ms = 0;
    double history_lat = 0.0, history_lon = 0.0; // last history point
    bool history_has_point = false;
    bool was_connected = false;
    bool online = false;            // an upload succeeded on this connection
    bool time_logged = false;

    while (1)
    {
        esp_task_wdt_reset();

        sos_msg_t msg;
        if (xQueueReceive(s_queue, &msg, pdMS_TO_TICKS(100)) == pdTRUE)
        {
            if (msg.type == SOS_MSG_TRIGGER)
            {
                // A new alert supersedes any undelivered update.
                sos_trigger.pending = true;
                sos_trigger.msg = msg;
                sos_update.pending = false;
            }
            else
            {
                sos_update.pending = true;
                sos_update.msg = msg;
            }
            last_sos_attempt_ms = 0;
        }

        if (!s_wifi_configured)
            continue;

        int64_t now = device_uptime_ms();

        if (!s_wifi_connected)
        {
            if (was_connected)
            {
                http_reset();
                was_connected = false;
                if (online)
                    buzzer_play(BUZZER_WIFI_LOST);
                online = false;
            }
            wifi_supervise(now);
            continue;
        }

        if (!was_connected)
        {
            was_connected = true;
            last_heartbeat_ms = 0; // report immediately after (re)connecting
            last_fence_refresh_ms = 0;
            last_places_ms = 0;
            wifi_remember_channel();
            ESP_LOGI(TAG, "Online path: IP after %lld ms on the link (%lld ms since boot)",
                     now - s_wifi_assoc_ms, now);
        }

        if (!time_logged && time_is_synced())
        {
            time_logged = true;
            ESP_LOGI(TAG, "Clock synchronized via SNTP.");
        }

        // 1. SOS has priority and is retried until delivered.
        if ((sos_trigger.pending || sos_update.pending) &&
            (last_sos_attempt_ms == 0 || now - last_sos_attempt_ms >= CLOUD_SOS_RETRY_MS))
        {
            last_sos_attempt_ms = now;
            if (sos_trigger.pending && send_sos(&sos_trigger.msg))
            {
                sos_trigger.pending = false;
                last_heartbeat_ms = 0; // reflect sosActive in /live too
            }
            // The update goes straight after its trigger is delivered.
            if (!sos_trigger.pending && sos_update.pending && send_sos(&sos_update.msg))
            {
                sos_update.pending = false;
            }
            now = device_uptime_ms();
        }

        // 2. Heartbeat (independent of GPS, SIM and modem) at the adaptive
        //    interval, or at once when the position moved noticeably;
        //    carries a history entry when the trail needs a new point.
        device_state_t s;
        device_state_snapshot(&s);
        s_interval_ms = choose_interval(&s, now);

        bool moved = s.has_location && sent_has_location &&
                     device_distance_m(sent_lat, sent_lon, s.latitude, s.longitude) >= CLOUD_UPLOAD_DISTANCE_M;
        bool first_location = s.has_location && !sent_has_location;

        if (last_heartbeat_ms == 0 || now - last_heartbeat_ms >= (int64_t)s_interval_ms ||
            ((moved || first_location) && now - last_heartbeat_ms >= 1000))
        {
            last_heartbeat_ms = now;
            wifi_refresh_rssi();
            device_state_snapshot(&s); // with the fresh RSSI

            // A trail point when the device moved, or now and then while
            // it stays put; never closer than CLOUD_HISTORY_MIN_INTERVAL_MS.
            double from_last = history_has_point
                                   ? device_distance_m(history_lat, history_lon, s.latitude, s.longitude)
                                   : 1e9;
            bool history_due = s.has_location &&
                               s.fix_seq != last_history_seq &&
                               (last_history_ms == 0 ||
                                now - last_history_ms >= CLOUD_HISTORY_MIN_INTERVAL_MS) &&
                               (from_last >= CLOUD_HISTORY_MIN_DISTANCE_M ||
                                now - last_history_ms >= CLOUD_HISTORY_STILL_MS);
            bool with_history = history_due && fix_belongs_in_history(&s, now);

            bool history_written = false;
            bool live_ok = send_update(&s, with_history, &history_written);

            if (live_ok && !online)
            {
                online = true;
                int64_t done = device_uptime_ms();
                s_link_online_ms = done - s_wifi_assoc_ms;
                if (s_boot_online_ms < 0)
                    s_boot_online_ms = done;
                ESP_LOGI(TAG, "Dashboard online: first upload %lld ms after Wi-Fi link, %lld ms since boot",
                         s_link_online_ms, done);
                buzzer_play(BUZZER_ONLINE);
            }

            if (live_ok && s.has_location)
            {
                sent_lat = s.latitude;
                sent_lon = s.longitude;
                sent_has_location = true;
            }

            if (history_written)
            {
                last_history_seq = s.fix_seq;
                last_history_ms = now;
                history_lat = s.latitude;
                history_lon = s.longitude;
                history_has_point = true;
            }
        }

        // Device sign-in after the first heartbeat (never delays it).
        if (online)
            auth_ensure(device_uptime_ms());

        // 3. Wi-Fi scan for indoor positioning (never during SOS); without
        //    a fresh GNSS fix the result is uploaded at once.
        now = device_uptime_ms();
        if (online && !s.sos_active)
        {
            bool fresh_fix = device_state_fix_is_fresh(&s, now);
            bool moving = fresh_fix && s.speed_valid && s.speed_kmh >= MOTION_SPEED_KMH;
            (void)moving;
            int64_t every = s.battery_low ? WIFI_SCAN_LOW_BATTERY_MS
                            : !fresh_fix  ? WIFI_SCAN_NO_FIX_MS
                                          : WIFI_SCAN_FIX_MS;
            if (last_scan_ms == 0 || now - last_scan_ms >= every)
            {
                last_scan_ms = now;
                if (wifi_scan_now() && !fresh_fix)
                {
                    // A recognised recorded place is better, and free.
                    wifi_match_t place;
                    if (!(wifi_locator_get_match(&place, WIFI_SCAN_MAX_AGE_MS) && place.exact))
                        net_locate(&s);
                    last_heartbeat_ms = 0;
                }
            }
            if (last_places_ms == 0 || now - last_places_ms >= GEOFENCE_REFRESH_MS)
            {
                last_places_ms = now;
                wifi_places_refresh();
            }
        }

#if GEOFENCE_ENABLED
        // 3. Safe zones: refreshed after the first heartbeat so they never
        //    delay it; exit/enter events uploaded oldest first.
        now = device_uptime_ms();
        if (online && (last_fence_refresh_ms == 0 || now - last_fence_refresh_ms >= GEOFENCE_REFRESH_MS))
        {
            last_fence_refresh_ms = now;
            geofence_refresh();
        }

        geofence_report_t fence_report;
        if (online && geofence_peek_report(&fence_report) &&
            (last_fence_attempt_ms == 0 || now - last_fence_attempt_ms >= CLOUD_SOS_RETRY_MS))
        {
            last_fence_attempt_ms = now;
            if (send_geofence_report(&fence_report))
            {
                geofence_report_done();
                last_fence_attempt_ms = 0;
            }
        }
        now = device_uptime_ms();
#endif

        // 4. Self-healing: Wi-Fi up but nothing uploads for a long time.
        device_state_t health;
        device_state_snapshot(&health);
        int64_t since_ok = now - (health.last_cloud_ok_ms > 0 ? health.last_cloud_ok_ms : 0);
        if (now > CLOUD_STALL_RESTART_MS && since_ok > CLOUD_STALL_RESTART_MS)
        {
            ESP_LOGE(TAG, "No successful upload for %d min with Wi-Fi up. Restarting.",
                     CLOUD_STALL_RESTART_MS / 60000);
            vTaskDelay(pdMS_TO_TICKS(200));
            esp_restart();
        }
    }
}

// =========================================================
// PUBLIC API
// =========================================================

void cloud_sync_start(void)
{
    s_queue = xQueueCreate(CLOUD_QUEUE_LEN, sizeof(sos_msg_t));

    wifi_init();

    xTaskCreate(cloud_task, "cloud_task", CLOUD_TASK_STACK, NULL, CLOUD_TASK_PRIORITY, NULL);
}

void cloud_sync_sos_triggered(void)
{
    if (s_queue == NULL)
        return;

    device_state_t s;
    device_state_snapshot(&s);

    sos_msg_t msg = {
        .type = SOS_MSG_TRIGGER,
        .source = s.has_location ? SOS_LOCATION_LAST_KNOWN : SOS_LOCATION_NONE,
        .lat = s.latitude,
        .lon = s.longitude,
    };
    snprintf(msg.event_id, sizeof(msg.event_id), "%08lx", (unsigned long)esp_random());

    if (xQueueSend(s_queue, &msg, 0) != pdTRUE)
    {
        ESP_LOGE(TAG, "SOS queue full; alert not queued");
    }
}

void cloud_sync_sos_update(const sos_report_t *report)
{
    if (s_queue == NULL || report == NULL)
        return;

    sos_msg_t msg = {
        .type = SOS_MSG_UPDATE,
        .report = *report,
    };

    if (xQueueSend(s_queue, &msg, 0) != pdTRUE)
    {
        ESP_LOGE(TAG, "SOS queue full; update not queued");
    }
}

bool cloud_sync_is_healthy(void)
{
    device_state_t s;
    device_state_snapshot(&s);
    return s.wifi_connected &&
           s.last_cloud_ok_ms > 0 &&
           (device_uptime_ms() - s.last_cloud_ok_ms) <= (3 * (int64_t)s_interval_ms + CLOUD_HTTP_TIMEOUT_MS);
}
