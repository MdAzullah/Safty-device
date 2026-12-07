#include "a9g_module.h"

#include "driver/uart.h"
#include "esp_log.h"
#include "esp_task_wdt.h"
#include "esp_timer.h"
#include "freertos/task.h"
#include "pins_config.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/semphr.h"
#include "freertos/stream_buffer.h"

static const char *TAG = "A9G";

static SemaphoreHandle_t s_uart_mutex = NULL;

// Consecutive commands that received no bytes at all (modem silent).
static volatile uint32_t s_silent_commands = 0;

// Background polling task; its commands are cut short while SOS needs the
// modem (see a9g_preempt_background).
static TaskHandle_t s_background_task = NULL;
static volatile bool s_preempt_background = false;
static bool s_last_read_aborted = false;

// Raw AT traffic is very chatty with periodic polling; enable when debugging.
#if A9G_VERBOSE_AT
#define A9G_LOG_AT(tag, ...) ESP_LOGI(tag, __VA_ARGS__)
#else
#define A9G_LOG_AT(tag, ...) ESP_LOGD(tag, __VA_ARGS__)
#endif

void a9g_uart_lock(void) {
  if (s_uart_mutex == NULL) {
    s_uart_mutex = xSemaphoreCreateMutex();
  }
  if (s_uart_mutex != NULL) {
    xSemaphoreTake(s_uart_mutex, portMAX_DELAY);
  }
}

void a9g_uart_unlock(void) {
  if (s_uart_mutex != NULL) {
    xSemaphoreGive(s_uart_mutex);
  }
}

// =========================================================
// TIME
// =========================================================

static int64_t now_us(void) { return esp_timer_get_time(); }

// =========================================================
// SOS PRIORITY
// =========================================================

void a9g_set_background_task(void) {
  s_background_task = xTaskGetCurrentTaskHandle();
}

void a9g_preempt_background(bool preempt) { s_preempt_background = preempt; }

static bool should_abort(void) {
  return s_preempt_background && s_background_task != NULL &&
         xTaskGetCurrentTaskHandle() == s_background_task;
}

// =========================================================
// UART RECEIVE ROUTER
// One task owns the A9G UART input. NMEA lines (starting with '$', or
// "+GPSRD:$" for the first sentence of a burst) go to the GNSS parser,
// which publishes one epoch per second; everything else (AT replies, the
// SMS '>' prompt, call status) goes to a stream buffer that the command
// functions read under the UART lock. The GNSS stream therefore runs
// continuously without corrupting command replies.
// =========================================================

#define AT_RX_BUFFER_SIZE 1024
#define RX_TASK_STACK 4096
// Above the cloud/modem tasks so the 9600-baud input is always drained.
#define RX_TASK_PRIORITY 7

static StreamBufferHandle_t s_at_rx = NULL;

// Call-related unsolicited lines seen by the router (they can arrive
// between AT+CLCC polls and would otherwise be dropped with old replies).
static char s_call_event[64] = "";
static volatile int64_t s_call_event_us = 0;

static void rx_start(void);
static void mask_numbers(char *s);

static int at_rx_read(uint8_t *byte, uint32_t wait_ms) {
  if (s_at_rx == NULL)
    return 0;
  return (int)xStreamBufferReceive(s_at_rx, byte, 1, pdMS_TO_TICKS(wait_ms));
}

// Drops replies nobody waited for. Called under the UART lock, so no task
// is blocked reading the buffer.
static void at_rx_reset(void) {
  if (s_at_rx != NULL)
    xStreamBufferReset(s_at_rx);
}

// =========================================================
// READ A9G RESPONSE
// =========================================================

static int read_response(char *buf, size_t buf_size, uint32_t timeout_ms) {
  if (buf == NULL || buf_size == 0)
    return 0;

  memset(buf, 0, buf_size);

  size_t total = 0;

  int64_t start = now_us();
  int64_t last_byte = start;

  // Generous idle timeout (4.0s) so cellular SMS / Network delays do not get
  // aborted early
  const int64_t idle_timeout_us = 4000 * 1000;

  s_last_read_aborted = false;

  while ((now_us() - start) < ((int64_t)timeout_ms * 1000)) {
    if (should_abort()) {
      s_last_read_aborted = true;
      break;
    }

    uint8_t byte;

    int len = at_rx_read(&byte, 50);

    if (len > 0) {
      last_byte = now_us();

      if (total < buf_size - 1) {
        buf[total++] = (char)byte;
        buf[total] = '\0';
      }

      // Normal command completion keywords
      if (strstr(buf, "\r\nOK\r\n") || strstr(buf, "\nOK\r\n") ||
          strstr(buf, "\nOK\n") || strstr(buf, "\r\nERROR\r\n") ||
          strstr(buf, "\nERROR\n") || strstr(buf, "+CME ERROR") ||
          strstr(buf, "+CMS ERROR") || strstr(buf, "+CMGS:") ||
          strstr(buf, "GPS NOT FIX")) {
        // Brief pause to read any remaining trailer bytes
        vTaskDelay(pdMS_TO_TICKS(20));
        while (at_rx_read(&byte, 10) > 0) {
          if (total < buf_size - 1) {
            buf[total++] = (char)byte;
            buf[total] = '\0';
          }
        }
        break;
      }
    } else {
      if (total > 0 && (now_us() - last_byte) > idle_timeout_us) {
        break;
      }
    }
  }

  return (int)total;
}

// =========================================================
// RESPONSE HELPERS
// =========================================================

static bool response_has_ok(const char *response) {
  if (response == NULL)
    return false;

  if (strstr(response, "ERROR") != NULL)
    return false;

  if (strstr(response, "+CME ERROR") != NULL)
    return false;

  if (strstr(response, "+CMS ERROR") != NULL)
    return false;

  return strstr(response, "OK") != NULL;
}

// Last SIM state reported by the modem, e.g. "READY", "SIM PIN",
// "NOT INSERTED", "SIM FAILURE", "NO RESPONSE".
static char s_sim_status[24] = "UNKNOWN";

// Parses an AT+CPIN? reply into s_sim_status. A9G firmware answers either
// "+CPIN: READY" or "+CPIN:READY", and reports a missing/failed SIM as
// "+CME ERROR: <n>".
static bool sim_is_ready(const char *response) {
  if (response == NULL || response[0] == '\0') {
    snprintf(s_sim_status, sizeof(s_sim_status), "NO RESPONSE");
    return false;
  }

  const char *cpin = strstr(response, "+CPIN:");
  if (cpin != NULL) {
    cpin += 6;
    while (*cpin == ' ')
      cpin++;

    size_t n = 0;
    while (cpin[n] != '\0' && cpin[n] != '\r' && cpin[n] != '\n' &&
           n < sizeof(s_sim_status) - 1) {
      s_sim_status[n] = cpin[n];
      n++;
    }
    s_sim_status[n] = '\0';

    return strncmp(s_sim_status, "READY", 5) == 0;
  }

  const char *cme = strstr(response, "+CME ERROR:");
  if (cme != NULL) {
    int code = atoi(cme + 11);
    switch (code) {
    case 10:
      snprintf(s_sim_status, sizeof(s_sim_status), "NOT INSERTED");
      break;
    case 13:
      snprintf(s_sim_status, sizeof(s_sim_status), "SIM FAILURE");
      break;
    case 14:
      snprintf(s_sim_status, sizeof(s_sim_status), "SIM BUSY");
      break;
    case 15:
      snprintf(s_sim_status, sizeof(s_sim_status), "SIM WRONG");
      break;
    default:
      snprintf(s_sim_status, sizeof(s_sim_status), "CME ERROR %d", code);
      break;
    }
    return false;
  }

  snprintf(s_sim_status, sizeof(s_sim_status), "UNRECOGNIZED");
  return false;
}

const char *a9g_sim_status(void) { return s_sim_status; }

static bool network_is_registered(const char *response) {
  if (response == NULL)
    return false;

  const char *creg = strstr(response, "+CREG:");

  if (creg == NULL)
    return false;

  int n = 0;
  int stat = 0;

  if (sscanf(creg, "+CREG: %d,%d", &n, &stat) != 2 &&
      sscanf(creg, "+CREG:%d,%d", &n, &stat) != 2) {
    return false;
  }

  return (stat == 1 || stat == 5);
}

// =========================================================
// SEND AT COMMAND (THREAD SAFE)
// =========================================================

bool a9g_send_at(const char *command, char *response_buf, size_t buf_size,
                 uint32_t timeout_ms) {
  if (command == NULL || response_buf == NULL || buf_size == 0) {
    return false;
  }

  a9g_uart_lock();

  // Drop stale replies (unsolicited codes, late answers)
  at_rx_reset();

  A9G_LOG_AT(TAG, "TX: %s", command);

  uart_write_bytes(A9G_UART_PORT, command, strlen(command));

  uart_write_bytes(A9G_UART_PORT, "\r\n", 2);

  int len = read_response(response_buf, buf_size, timeout_ms);

  A9G_LOG_AT(TAG, "RX: %s", response_buf);

  // A command cut short for SOS says nothing about modem health.
  if (len > 0) {
    s_silent_commands = 0;
  } else if (!s_last_read_aborted) {
    s_silent_commands++;
  }

  a9g_uart_unlock();

  return len > 0;
}

uint32_t a9g_silent_command_count(void) { return s_silent_commands; }

// =========================================================
// INITIALIZE A9G
// Installs the UART once and verifies the AT link. SIM, network and SMS
// are configured separately so a missing SIM never blocks GPS or Wi-Fi.
// Safe to call repeatedly to recover a modem that stopped responding.
// =========================================================

bool a9g_init(void) {
  if (!uart_is_driver_installed(A9G_UART_PORT)) {
    uart_config_t uart_config = {.baud_rate = A9G_BAUD_RATE,
                                 .data_bits = UART_DATA_8_BITS,
                                 .parity = UART_PARITY_DISABLE,
                                 .stop_bits = UART_STOP_BITS_1,
                                 .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
                                 .source_clk = UART_SCLK_DEFAULT};

    ESP_ERROR_CHECK(uart_driver_install(A9G_UART_PORT, A9G_UART_BUF_SIZE,
                                        A9G_UART_BUF_SIZE, 0, NULL, 0));

    ESP_ERROR_CHECK(uart_param_config(A9G_UART_PORT, &uart_config));

    ESP_ERROR_CHECK(uart_set_pin(A9G_UART_PORT, A9G_TX_PIN, A9G_RX_PIN,
                                 UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE));

    rx_start();

    vTaskDelay(pdMS_TO_TICKS(BOOT_SETTLE_DELAY_MS));
  }

  char resp[256];

  for (int retry = 0; retry < 5; retry++) {
    a9g_send_at("ATE0", resp, sizeof(resp), 1500);

    if (a9g_send_at("AT", resp, sizeof(resp), 2000) && response_has_ok(resp)) {
      ESP_LOGI(TAG, "A9G UART communication OK.");

      return true;
    }

    ESP_LOGW(TAG, "A9G AT response not received. Retry %d/5", retry + 1);

    vTaskDelay(pdMS_TO_TICKS(1000));
  }

  ESP_LOGE(
      TAG,
      "A9G communication failed. Check power, TX/RX wiring and baud rate.");

  return false;
}

// =========================================================
// CELLULAR STATUS (single, quick queries)
// =========================================================

bool a9g_check_sim(void) {
  char resp[128];

  if (!a9g_send_at("AT+CPIN?", resp, sizeof(resp), 2000)) {
    resp[0] = '\0';
  }

  bool ready = sim_is_ready(resp);

  if (!ready) {
    // Raw reply helps diagnose formats this parser does not know.
    for (char *p = resp; *p; ++p) {
      if (*p == '\r' || *p == '\n')
        *p = ' ';
    }
    ESP_LOGW(TAG, "SIM not ready (%s). Modem reply: %s", s_sim_status, resp);
  }

  return ready;
}

bool a9g_check_registration(void) {
  char resp[128];

  return a9g_send_at("AT+CREG?", resp, sizeof(resp), 2000) &&
         network_is_registered(resp);
}

bool a9g_setup_sms(void) {
  char resp[128];

  if (!a9g_send_at("AT+CMGF=1", resp, sizeof(resp), 2000) ||
      !response_has_ok(resp)) {
    ESP_LOGW(TAG, "Could not enable SMS text mode.");

    return false;
  }

  if (!a9g_send_at("AT+CSCS=\"GSM\"", resp, sizeof(resp), 2000) ||
      !response_has_ok(resp)) {
    ESP_LOGW(TAG, "Could not set GSM character set.");
  }

  ESP_LOGI(TAG, "A9G SMS service ready.");
  return true;
}

// =========================================================
// ENABLE GPS
// =========================================================

bool a9g_enable_gps(void) {
  char resp[128];

  bool ok = a9g_send_at("AT+GPS=1", resp, sizeof(resp), 3000) &&
            response_has_ok(resp);

  if (ok) {
    ESP_LOGI(TAG, "GPS enabled.");
  } else {
    ESP_LOGE(TAG, "Failed to enable GPS.");
  }

  return ok;
}

void a9g_capability_probe(void) {
  // Query ("?") and test ("=?") forms only, plus identity commands.
  static const char *const commands[] = {
      "ATI",          "AT+GMR",        "AT+CGMR",      "AT+GPSMD=?",
      "AT+GPSRD=?",   "AT+GPSLP?",     "AT+AGPS?",     "AT+AGPS=?",
      "AT+LOCATION=?", "AT+CGATT?",    "AT+CGDCONT?",  "AT+CGACT?",
      "AT+CIPSTATUS", "AT+CIPSTART=?", "AT+HTTPGET=?", "AT+CMUX=?",
      "AT+IPR?",      "AT+IPR=?",      "AT+CCED=?",    "AT+CREG=?",
      "AT+COPS?",     "AT+CGREG?",
  };
  char resp[256];

  ESP_LOGI(TAG, "Capability probe (read-only, %u commands)...",
           (unsigned)(sizeof(commands) / sizeof(commands[0])));

  for (size_t i = 0; i < sizeof(commands) / sizeof(commands[0]); i++) {
    if (should_abort())
      return; // SOS needs the modem; the probe runs again next boot

    esp_task_wdt_reset(); // the probe can take ~1 min when nothing answers
    bool answered = a9g_send_at(commands[i], resp, sizeof(resp), 2500);
    for (char *p = resp; *p; ++p) {
      if (*p == '\r' || *p == '\n')
        *p = ' ';
    }
    ESP_LOGI(TAG, "CAP %-14s -> %s", commands[i], answered ? resp : "(no response)");
  }

  ESP_LOGI(TAG, "Capability probe done.");
}

void a9g_gnss_setup(void) {
  char resp[128];

  if (!a9g_send_at("AT+GPSMD?", resp, sizeof(resp), 2000)) {
    ESP_LOGW(TAG, "GNSS mode query: no response.");
    return;
  }

  const char *tag = strstr(resp, "+GPSMD:");
  if (tag == NULL) {
    for (char *p = resp; *p; ++p) {
      if (*p == '\r' || *p == '\n')
        *p = ' ';
    }
    ESP_LOGI(TAG, "GNSS mode query not supported (%s); keeping the module default.", resp);
    return;
  }

  tag += 7;
  while (*tag == ' ')
    tag++;
  int mode = atoi(tag);

  ESP_LOGI(TAG, "GNSS mode %d (%s).", mode,
           mode == 2 ? "GPS + BeiDou" : mode == 1 ? "GPS only" : "unknown");

  if (mode == 1) {
    bool ok = a9g_send_at("AT+GPSMD=2", resp, sizeof(resp), 3000) && response_has_ok(resp);
    ESP_LOGI(TAG, "GNSS mode set to GPS + BeiDou: %s.", ok ? "OK" : "rejected");
  }
}

// =========================================================
// PARSE GPS LOCATION
// =========================================================
//
// A9G can return:
//
// AT+LOCATION=2
//
// 28.123456,77.123456
//
// OK
//
// OR:
//
// +LOCATION: 28.123456,77.123456
//
// This parser supports both.
// =========================================================

static bool parse_location(const char *response, double *lat, double *lon) {
  if (response == NULL || lat == NULL || lon == NULL) {
    return false;
  }

  // -----------------------------------------------------
  // First try +LOCATION: latitude,longitude
  // -----------------------------------------------------

  const char *location_tag = strstr(response, "+LOCATION:");

  if (location_tag != NULL) {
    double parsed_lat = 0.0;
    double parsed_lon = 0.0;

    if (sscanf(location_tag, "+LOCATION: %lf , %lf", &parsed_lat,
               &parsed_lon) == 2 ||
        sscanf(location_tag, "+LOCATION:%lf,%lf", &parsed_lat, &parsed_lon) ==
            2) {
      if (parsed_lat >= -90.0 && parsed_lat <= 90.0 && parsed_lon >= -180.0 &&
          parsed_lon <= 180.0 && !(parsed_lat == 0.0 && parsed_lon == 0.0)) {
        *lat = parsed_lat;
        *lon = parsed_lon;

        return true;
      }
    }
  }

  // -----------------------------------------------------
  // A9G commonly returns raw:
  //
  // 28.123456,77.123456
  //
  // Search every line for two numbers.
  // -----------------------------------------------------

  char copy[256];

  strncpy(copy, response, sizeof(copy) - 1);

  copy[sizeof(copy) - 1] = '\0';

  char *saveptr = NULL;

  char *line = strtok_r(copy, "\r\n", &saveptr);

  while (line != NULL) {
    double parsed_lat = 0.0;
    double parsed_lon = 0.0;

    if (sscanf(line, " %lf , %lf", &parsed_lat, &parsed_lon) == 2) {
      if (parsed_lat >= -90.0 && parsed_lat <= 90.0 && parsed_lon >= -180.0 &&
          parsed_lon <= 180.0 && !(parsed_lat == 0.0 && parsed_lon == 0.0)) {
        *lat = parsed_lat;
        *lon = parsed_lon;

        return true;
      }
    }

    line = strtok_r(NULL, "\r\n", &saveptr);
  }

  return false;
}

// =========================================================
// GPS REQUEST WITH TIMEOUT
// =========================================================

a9g_gps_result_t a9g_read_gps(double *lat, double *lon, uint32_t timeout_ms) {
  if (lat == NULL || lon == NULL)
    return A9G_GPS_NO_RESPONSE;

  char resp[256];

  bool received = a9g_send_at("AT+LOCATION=2", resp, sizeof(resp), timeout_ms);

  if (!received) {
    ESP_LOGW(TAG, "GPS command produced no response.");

    return A9G_GPS_NO_RESPONSE;
  }

  if (parse_location(resp, lat, lon)) {
    return A9G_GPS_FIX;
  }

  return A9G_GPS_NO_FIX;
}

bool a9g_try_get_gps_location_timeout(double *lat, double *lon,
                                      uint32_t timeout_ms) {
  return a9g_read_gps(lat, lon, timeout_ms) == A9G_GPS_FIX;
}

// =========================================================
// NORMAL GPS REQUEST
// =========================================================

bool a9g_try_get_gps_location(double *lat, double *lon) {
  return a9g_try_get_gps_location_timeout(lat, lon, AT_DEFAULT_TIMEOUT_MS);
}

// =========================================================
// WAIT FOR SMS PROMPT
// =========================================================

static bool wait_for_sms_prompt(uint32_t timeout_ms) {
  int64_t start = now_us();

  while ((now_us() - start) < ((int64_t)timeout_ms * 1000)) {
    // A background SMS (geofence) must not hold the UART while SOS waits.
    if (should_abort()) {
      s_last_read_aborted = true;
      return false;
    }

    uint8_t byte;

    if (at_rx_read(&byte, 50) > 0) {
      if (byte == '>') {
        return true;
      }
    }
  }

  return false;
}

// =========================================================
// SEND SMS
// =========================================================

bool a9g_send_sms(const char *number, const char *message) {
  if (number == NULL || message == NULL) {
    return false;
  }

  char resp[256];

  // -----------------------------------------------------
  // SMS TEXT MODE
  // -----------------------------------------------------

  if (!a9g_send_at("AT+CMGF=1", resp, sizeof(resp), 3000) ||
      !response_has_ok(resp)) {
    ESP_LOGE(TAG, "SMS: failed to enter text mode.");

    return false;
  }

  a9g_uart_lock();

  at_rx_reset();

  // -----------------------------------------------------
  // CMGS
  // -----------------------------------------------------

  char command[64];

  snprintf(command, sizeof(command), "AT+CMGS=\"%s\"", number);

  ESP_LOGI(TAG, "SMS TX: %s", command);

  uart_write_bytes(A9G_UART_PORT, command, strlen(command));

  uart_write_bytes(A9G_UART_PORT, "\r\n", 2);

  // -----------------------------------------------------
  // WAIT FOR >
  // -----------------------------------------------------

  if (!wait_for_sms_prompt(5000)) {
    // ESC cancels the pending message so the modem accepts commands again.
    uint8_t esc = 0x1B;
    uart_write_bytes(A9G_UART_PORT, (const char *)&esc, 1);

    ESP_LOGE(TAG, "SMS failed: no '>' prompt.");

    a9g_uart_unlock();
    return false;
  }

  ESP_LOGI(TAG, "SMS prompt received.");

  // -----------------------------------------------------
  // SEND MESSAGE
  // -----------------------------------------------------

  uart_write_bytes(A9G_UART_PORT, message, strlen(message));

  // CTRL+Z
  uint8_t ctrl_z = 0x1A;

  uart_write_bytes(A9G_UART_PORT, (const char *)&ctrl_z, 1);

  // -----------------------------------------------------
  // WAIT FOR RESULT
  // -----------------------------------------------------

  int len = read_response(resp, sizeof(resp), SMS_SEND_TIMEOUT_MS);

  a9g_uart_unlock();

  ESP_LOGI(TAG, "SMS response: %s", resp);

  if (len <= 0) {
    ESP_LOGE(TAG, "SMS failed: no response.");

    return false;
  }

  if (strstr(resp, "+CMGS:") != NULL && strstr(resp, "ERROR") == NULL) {
    ESP_LOGI(TAG, "SMS SENT SUCCESSFULLY.");

    return true;
  }

  if (strstr(resp, "OK") != NULL && strstr(resp, "ERROR") == NULL) {
    ESP_LOGI(TAG, "SMS SENT.");

    return true;
  }

  ESP_LOGE(TAG, "SMS sending failed.");

  return false;
}

// =========================================================
// MAKE CALL
// =========================================================

bool a9g_make_call(const char *number) {
  if (number == NULL)
    return false;

  char command[64];
  char resp[128];

  snprintf(command, sizeof(command), "ATD%s;", number);

  ESP_LOGW(TAG, "Calling guardian: %s", number);

  bool got_response = a9g_send_at(command, resp, sizeof(resp), 5000);

  if (!got_response) {
    ESP_LOGE(TAG, "Call: no response from A9G.");

    return false;
  }

  // ERROR means command rejected.
  if (strstr(resp, "ERROR") != NULL || strstr(resp, "+CME ERROR") != NULL) {
    ESP_LOGE(TAG, "Call command rejected.");

    return false;
  }

  if (strstr(resp, "OK") != NULL) {
    ESP_LOGI(TAG, "Emergency call initiated.");

    return true;
  }

  ESP_LOGW(TAG, "Unexpected call response: %s", resp);

  return false;
}

// =========================================================
// HANG UP
// =========================================================

void a9g_hangup(void) {
  char resp[64];

  a9g_send_at("ATH", resp, sizeof(resp), 3000);
}

// =========================================================
// CALL STATUS (AT+CLCC)
// =========================================================
//
// +CLCC: <id>,<dir>,<stat>,<mode>,<mpty>[,"<number>",<type>]
// stat: 0 active, 1 held, 2 dialing, 3 alerting (ringing). A reply with no
// +CLCC line means no call is in progress.
// =========================================================

a9g_call_status_t a9g_get_call_status(void) {
  char resp[256];

  if (!a9g_send_at("AT+CLCC", resp, sizeof(resp), 2000)) {
    return A9G_CALL_UNKNOWN;
  }

  {
    static char last[96] = "";
    char flat[96];
    strncpy(flat, resp, sizeof(flat) - 1); // first part is enough for the log
    flat[sizeof(flat) - 1] = '\0';
    for (char *p = flat; *p; ++p) {
      if (*p == '\r' || *p == '\n')
        *p = ' ';
    }
    mask_numbers(flat);
    if (strcmp(flat, last) != 0) {
      snprintf(last, sizeof(last), "%s", flat);
      ESP_LOGI(TAG, "CLCC: %s", flat);
    }
  }

  a9g_call_status_t status = A9G_CALL_IDLE;
  bool any_call = false;

  for (const char *p = strstr(resp, "+CLCC:"); p != NULL;
       p = strstr(p + 6, "+CLCC:")) {
    int id = 0, dir = 0, stat = 0;

    if (sscanf(p, "+CLCC: %d,%d,%d", &id, &dir, &stat) != 3 &&
        sscanf(p, "+CLCC:%d,%d,%d", &id, &dir, &stat) != 3) {
      continue;
    }

    any_call = true;

    if (stat == 0 || stat == 1) {
      status = A9G_CALL_ACTIVE;
    } else if (stat == 3 && status != A9G_CALL_ACTIVE) {
      status = A9G_CALL_RINGING;
    } else if (stat == 2 && status == A9G_CALL_IDLE) {
      status = A9G_CALL_DIALING;
    }
  }

  if (any_call) {
    return status;
  }

  // Call-ended codes may arrive in the same read as the reply.
  if (strstr(resp, "NO CARRIER") != NULL || strstr(resp, "BUSY") != NULL ||
      strstr(resp, "NO ANSWER") != NULL) {
    return A9G_CALL_IDLE;
  }

  return response_has_ok(resp) ? A9G_CALL_IDLE : A9G_CALL_UNKNOWN;
}

// =========================================================
// BATTERY QUERY (AT+CBC)
// =========================================================

bool a9g_get_battery(int *pct, int *voltage_mv, int *bcs_out) {
  if (pct == NULL)
    return false;

  char resp[128];
  if (!a9g_send_at("AT+CBC?", resp, sizeof(resp), 2000)) {
    return false;
  }

  // Response format: +CBC: <bcs>,<bcl>,<voltage> e.g. +CBC: 0, 78, 4120
  const char *tag = strstr(resp, "+CBC:");
  if (tag == NULL) {
    return false;
  }

  int bcs = 0, bcl = -1, mv = -1;
  if (sscanf(tag, "+CBC: %d , %d , %d", &bcs, &bcl, &mv) < 2 &&
      sscanf(tag, "+CBC:%d,%d,%d", &bcs, &bcl, &mv) < 2) {
    return false;
  }

  if (bcl < 0 || bcl > 100) {
    return false;
  }

  *pct = bcl;
  if (voltage_mv)
    *voltage_mv = (mv > 0) ? mv : -1;
  if (bcs_out)
    *bcs_out = (bcs >= 0 && bcs <= 3) ? bcs : -1;
  return true;
}

// =========================================================
// SIGNAL QUALITY QUERY (AT+CSQ)
// =========================================================

bool a9g_get_cell(a9g_cell_t *out) {
  static bool raw_logged = false;
  char resp[256];

  if (out == NULL || !a9g_send_at("AT+CCED=0,1", resp, sizeof(resp), 3000))
    return false;

  if (!raw_logged) {
    raw_logged = true;
    char flat[160];
    strncpy(flat, resp, sizeof(flat) - 1);
    flat[sizeof(flat) - 1] = '\0';
    for (char *p = flat; *p; ++p) {
      if (*p == '\r' || *p == '\n')
        *p = ' ';
    }
    ESP_LOGI(TAG, "Cell info (AT+CCED) reply format: %s", flat);
  }

  // Expected "+CCED:...<mcc>,<mnc>,<lac hex>,<ci hex>,...": find the first
  // field group that looks like a valid MCC/MNC followed by two hex codes.
  const char *p = strstr(resp, "+CCED:");
  if (p == NULL)
    return false;
  for (p += 6; *p; ++p) {
    if (*p < '0' || *p > '9')
      continue;
    int mcc = 0, mnc = 0;
    unsigned lac = 0, cid = 0;
    if (sscanf(p, "%d,%d,%x,%x", &mcc, &mnc, &lac, &cid) == 4 && mcc >= 200 && mcc <= 799 &&
        mnc >= 0 && mnc <= 999 && lac > 0 && cid > 0) {
      out->mcc = mcc;
      out->mnc = mnc;
      out->lac = (int)lac;
      out->cid = (int)cid;
      return true;
    }
    while (*p >= '0' && *p <= '9')
      p++; // try the next number
    if (*p == '\0')
      break;
  }
  return false;
}

bool a9g_get_csq(int *csq) {
  if (csq == NULL)
    return false;

  char resp[128];
  if (!a9g_send_at("AT+CSQ", resp, sizeof(resp), 2000)) {
    return false;
  }

  const char *tag = strstr(resp, "+CSQ:");
  int rssi = 99;
  int ber = 99;
  if (tag == NULL || (sscanf(tag, "+CSQ: %d , %d", &rssi, &ber) < 1 &&
                      sscanf(tag, "+CSQ:%d,%d", &rssi, &ber) < 1)) {
    return false;
  }

  // 99 = not known or not detectable
  *csq = (rssi >= 0 && rssi <= 31) ? rssi : -1;
  return true;
}

// =========================================================
// NMEA (AT+GPSRD)
// Receiver-reported fix status, speed, course, satellites and HDOP.
// The stream is enabled only for a short listen window, under the UART
// lock, then switched off again so AT command parsing is unaffected.
// =========================================================

#define NMEA_MAX_FIELDS 22

#define NMEA_MAX_SATS 48

// Accumulators for the listen window (only touched under the UART lock).
static struct {
  double sum_w;
  double sum_lat;
  double sum_lon;
  // Latest SNR per satellite (GSV repeats every epoch).
  struct {
    uint8_t sys;
    uint8_t prn;
    uint8_t snr;
  } sats[NMEA_MAX_SATS];
  int sat_count;
} s_nmea_acc;

static a9g_gnss_system_t nmea_system(const char *talker) {
  if (strncmp(talker, "GP", 2) == 0)
    return A9G_GNSS_GPS;
  if (strncmp(talker, "BD", 2) == 0 || strncmp(talker, "GB", 2) == 0)
    return A9G_GNSS_BEIDOU;
  if (strncmp(talker, "GL", 2) == 0)
    return A9G_GNSS_GLONASS;
  if (strncmp(talker, "GA", 2) == 0)
    return A9G_GNSS_GALILEO;
  return A9G_GNSS_OTHER;
}

static void nmea_note_snr(a9g_gnss_system_t sys, int prn, int snr) {
  for (int i = 0; i < s_nmea_acc.sat_count; i++) {
    if (s_nmea_acc.sats[i].sys == sys && s_nmea_acc.sats[i].prn == prn) {
      s_nmea_acc.sats[i].snr = (uint8_t)snr;
      return;
    }
  }
  if (s_nmea_acc.sat_count < NMEA_MAX_SATS) {
    s_nmea_acc.sats[s_nmea_acc.sat_count].sys = (uint8_t)sys;
    s_nmea_acc.sats[s_nmea_acc.sat_count].prn = (uint8_t)prn;
    s_nmea_acc.sats[s_nmea_acc.sat_count].snr = (uint8_t)snr;
    s_nmea_acc.sat_count++;
  }
}

// Signal summary: satellites with a signal, strongest, mean of the 4 best
// (a fix needs at least 4; their strength says most about the antenna).
static void nmea_signal_summary(a9g_nmea_t *out) {
  int best[4] = {0, 0, 0, 0};
  out->tracked = 0;
  for (int i = 0; i < s_nmea_acc.sat_count; i++) {
    int snr = s_nmea_acc.sats[i].snr;
    if (snr <= 0)
      continue;
    out->tracked++;
    for (int k = 0; k < 4; k++) {
      if (snr > best[k]) {
        for (int m = 3; m > k; m--)
          best[m] = best[m - 1];
        best[k] = snr;
        break;
      }
    }
  }
  if (out->tracked == 0) {
    out->snr_avg = -1;
    out->snr_max = -1;
    return;
  }
  int n = out->tracked < 4 ? out->tracked : 4;
  int sum = 0;
  for (int k = 0; k < n; k++)
    sum += best[k];
  out->snr_avg = sum / n;
  out->snr_max = best[0];
}

static void nmea_note_type(a9g_nmea_t *out, const char *tag) {
  if (strstr(out->types, tag) != NULL)
    return;
  size_t used = strlen(out->types);
  if (used + strlen(tag) + 2 < sizeof(out->types)) {
    if (used > 0)
      out->types[used++] = ' ';
    strcpy(out->types + used, tag);
  }
}

// Validates "*hh" checksum of a sentence starting at '$'.
static bool nmea_checksum_ok(const char *sentence) {
  const char *star = strchr(sentence, '*');
  if (star == NULL || star[1] == '\0' || star[2] == '\0')
    return false;

  uint8_t sum = 0;
  for (const char *p = sentence + 1; p < star; ++p)
    sum ^= (uint8_t)*p;

  char hex[3] = {star[1], star[2], '\0'};
  return sum == (uint8_t)strtol(hex, NULL, 16);
}

// Splits on ',' keeping empty fields. Modifies `s`. Returns field count.
static int nmea_split(char *s, char *fields[], int max_fields) {
  int count = 0;
  char *p = s;

  while (count < max_fields) {
    fields[count++] = p;
    char *comma = strchr(p, ',');
    if (comma == NULL)
      break;
    *comma = '\0';
    p = comma + 1;
  }

  // Strip the checksum from the last field
  char *star = strchr(fields[count - 1], '*');
  if (star != NULL)
    *star = '\0';

  return count;
}

// "ddmm.mmmm" + hemisphere -> signed decimal degrees
static bool nmea_coord(const char *value, const char *hemi, double *out) {
  if (value == NULL || hemi == NULL || value[0] == '\0' || hemi[0] == '\0')
    return false;

  double raw = atof(value);
  int degrees = (int)(raw / 100.0);
  double result = degrees + (raw - degrees * 100.0) / 60.0;

  if (hemi[0] == 'S' || hemi[0] == 'W')
    result = -result;

  *out = result;
  return true;
}

static void nmea_parse_sentence(char *sentence, a9g_nmea_t *out) {
  if (!nmea_checksum_ok(sentence))
    return;

  // Keep a raw copy before nmea_split() cuts the sentence into fields.
  if (strlen(sentence) > 6) {
    if (strncmp(sentence + 3, "GGA", 3) == 0)
      snprintf(out->raw_gga, sizeof(out->raw_gga), "%s", sentence);
    else if (strncmp(sentence + 3, "GSV", 3) == 0 && out->raw_gsv[0] == '\0')
      snprintf(out->raw_gsv, sizeof(out->raw_gsv), "%s", sentence);
  }

  char *f[NMEA_MAX_FIELDS];
  int n = nmea_split(sentence, f, NMEA_MAX_FIELDS);
  if (n < 1 || strlen(f[0]) < 6)
    return;

  // Talker-independent type: $GPRMC, $GNRMC, $BDGGA ...
  const char *talker = f[0] + 1;
  const char *type = f[0] + 3;
  out->sentences++;
  nmea_note_type(out, f[0] + 1);

  if (strcmp(type, "RMC") == 0 && n >= 9) {
    // 1 time, 2 status, 3 lat, 4 N/S, 5 lon, 6 E/W, 7 knots, 8 course
    double lat = 0.0;
    double lon = 0.0;

    if (f[2][0] == 'A' && nmea_coord(f[3], f[4], &lat) &&
        nmea_coord(f[5], f[6], &lon) && !(lat == 0.0 && lon == 0.0)) {
      out->rmc_valid = true;
      if (f[7][0] != '\0')
        out->speed_kmh = atof(f[7]) * 1.852;
      if (f[8][0] != '\0')
        out->course_deg = atof(f[8]);

      // Position from RMC only while no GGA epoch has been averaged.
      if (out->epochs == 0) {
        out->fix = true;
        out->lat = lat;
        out->lon = lon;
      }
    }
  } else if (strcmp(type, "GGA") == 0 && n >= 9) {
    // 6 quality, 7 satellites, 8 HDOP
    int quality = atoi(f[6]);
    int sats = (f[7][0] != '\0') ? atoi(f[7]) : -1;
    double hdop = (f[8][0] != '\0') ? atof(f[8]) : -1.0;
    out->gga++;
    out->quality = quality;

    if (sats >= 0)
      out->satellites = sats;

    double lat = 0.0;
    double lon = 0.0;
    bool has_position = nmea_coord(f[2], f[3], &lat) && nmea_coord(f[4], f[5], &lon) &&
                        !(lat == 0.0 && lon == 0.0);
    if (!has_position) {
      if (hdop > 0.0)
        out->hdop = hdop;
      return;
    }

    // 1 GPS, 2 DGPS, 4 RTK, 5 float RTK. 6 (dead reckoning) and 7/8
    // (manual/simulated) are not measurements of where the device is.
    bool good_quality = quality == 1 || quality == 2 || quality == 4 || quality == 5;
    bool enough_sats = sats < 0 || sats >= GPS_MIN_SATELLITES;
    bool good_hdop = hdop <= 0.0 || hdop <= GPS_MAX_HDOP_ACCEPT;

    if (!good_quality || !enough_sats || !good_hdop) {
      out->rejected++;
      if (hdop > 0.0 && out->epochs == 0)
        out->hdop = hdop;
      return;
    }

    // Inverse-variance weighting: an epoch with half the HDOP counts 4x.
    double h = (hdop > 0.0) ? hdop : 2.0;
    double w = 1.0 / (h * h);
    s_nmea_acc.sum_w += w;
    s_nmea_acc.sum_lat += lat * w;
    s_nmea_acc.sum_lon += lon * w;

    out->epochs++;
    out->fix = true;
    out->lat = s_nmea_acc.sum_lat / s_nmea_acc.sum_w;
    out->lon = s_nmea_acc.sum_lon / s_nmea_acc.sum_w;
    if (hdop > 0.0 && (out->epochs == 1 || hdop < out->hdop))
      out->hdop = hdop;
  } else if (strcmp(type, "GSA") == 0 && n >= 3) {
    // 2 fix type: 1 none, 2 = 2D, 3 = 3D (one GSA per constellation);
    // 3-14 IDs of the satellites used. A combined $GNGSA names its system
    // in field 18 (NMEA 4.1: 1 GPS, 2 GLONASS, 3 Galileo, 4 BeiDou).
    int dim = atoi(f[2]);
    if (dim > out->fix_dim && dim <= 3)
      out->fix_dim = dim;

    a9g_gnss_system_t sys = nmea_system(talker);
    if (sys == A9G_GNSS_OTHER && n >= 19) {
      int id = atoi(f[18]);
      sys = id == 1 ? A9G_GNSS_GPS : id == 2 ? A9G_GNSS_GLONASS : id == 3 ? A9G_GNSS_GALILEO
          : id == 4 ? A9G_GNSS_BEIDOU : A9G_GNSS_OTHER;
    }
    int used = 0;
    for (int i = 3; i <= 14 && i < n; i++) {
      if (f[i][0] != '\0')
        used++;
    }
    if (used > out->used[sys])
      out->used[sys] = used;
  } else if (strcmp(type, "GSV") == 0 && n >= 4 && f[3][0] != '\0') {
    // 3 satellites in view for this constellation (repeated per page);
    // then up to 4 blocks of PRN, elevation, azimuth, SNR (dB-Hz).
    a9g_gnss_system_t sys = nmea_system(talker);
    int view = atoi(f[3]);
    if (view > out->view[sys])
      out->view[sys] = view;

    for (int b = 4; b + 3 < n; b += 4) {
      if (f[b][0] == '\0')
        continue;
      int prn = atoi(f[b]);
      int snr = (f[b + 3][0] != '\0') ? atoi(f[b + 3]) : 0;
      if (prn > 0 && prn < 256 && snr >= 0 && snr < 100)
        nmea_note_snr(sys, prn, snr);
    }

    out->sats_in_view = 0;
    for (int i = 0; i < A9G_GNSS_COUNT; i++)
      out->sats_in_view += out->view[i];
  }
}

// =========================================================
// CONTINUOUS GNSS EPOCHS
// The RX task parses every sentence into s_epoch_acc. An epoch ends at
// RMC (this A9G sends GGA, GSA, GSV, RMC, VTG each second) or when a new
// GGA arrives first; it is then published for the modem task.
// =========================================================

static SemaphoreHandle_t s_epoch_lock = NULL;
static a9g_nmea_t s_epoch_acc;      // filled by the RX task only
static a9g_nmea_t s_epoch_pub;      // last complete epoch
static uint32_t s_epoch_seq = 0;
static volatile int64_t s_last_nmea_us = 0;

static void epoch_reset(a9g_nmea_t *e) {
  memset(e, 0, sizeof(*e));
  memset(&s_nmea_acc, 0, sizeof(s_nmea_acc));
  e->speed_kmh = -1.0;
  e->course_deg = -1.0;
  e->satellites = -1;
  e->sats_in_view = -1;
  e->hdop = -1.0;
  e->quality = -1;
}

static void epoch_finish(void) {
  a9g_nmea_t *e = &s_epoch_acc;

  // RMC alone cannot vouch for a position the GGA checks rejected.
  if (e->epochs == 0 && e->rejected > 0)
    e->fix = false;

  nmea_signal_summary(e);

  xSemaphoreTake(s_epoch_lock, portMAX_DELAY);
  s_epoch_pub = *e;
  s_epoch_seq++;
  xSemaphoreGive(s_epoch_lock);

  A9G_LOG_AT(TAG, "NMEA epoch: fix=%d, sats %d/%d, hdop=%.1f",
             e->fix, e->satellites, e->sats_in_view, e->hdop);
  epoch_reset(e);
}

// One sentence starting at '$'.
static void gnss_feed_sentence(char *sentence) {
  bool is_gga = strlen(sentence) > 6 && strncmp(sentence + 3, "GGA", 3) == 0;
  bool is_rmc = strlen(sentence) > 6 && strncmp(sentence + 3, "RMC", 3) == 0;

  if (is_gga && s_epoch_acc.gga > 0)
    epoch_finish(); // previous epoch had no RMC

  unsigned before = s_epoch_acc.sentences;
  nmea_parse_sentence(sentence, &s_epoch_acc);
  if (s_epoch_acc.sentences != before)
    s_last_nmea_us = now_us();

  if (is_rmc && s_epoch_acc.sentences != before)
    epoch_finish();
}

// A line may carry several sentences.
static void gnss_feed_line(char *line) {
  char *start = strchr(line, '$');

  while (start != NULL) {
    char *next = strchr(start + 1, '$');
    if (next != NULL)
      *next = '\0';

    gnss_feed_sentence(start);

    if (next == NULL)
      break;
    *next = '$';
    start = next;
  }
}

// Masks digits inside quotes (phone numbers) before logging.
static void mask_numbers(char *s) {
  bool quoted = false;
  for (char *p = s; *p; ++p) {
    if (*p == '"')
      quoted = !quoted;
    else if (quoted && *p >= '0' && *p <= '9')
      *p = '#';
  }
}

static void note_call_event(const char *line) {
  static const char *const keys[] = {"NO CARRIER", "BUSY", "NO ANSWER", "NO DIALTONE",
                                     "+CIEV", "RING", "+CLIP", "CONNECT", "+CEND", "+CMS ERROR"};
  for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
    if (strstr(line, keys[i]) != NULL) {
      char event[sizeof(s_call_event)];
      snprintf(event, sizeof(event), "%s", line);
      mask_numbers(event);
      // The A9G repeats status codes (e.g. a burst at power-up): log a
      // code only when it changes or after 10 s.
      int64_t t = now_us();
      bool repeat = strcmp(event, s_call_event) == 0 && (t - s_call_event_us) < 10 * 1000 * 1000;
      memcpy(s_call_event, event, sizeof(s_call_event));
      s_call_event_us = t;
      if (!repeat)
        ESP_LOGI(TAG, "Modem event: %s", s_call_event);
      return;
    }
  }
}

void a9g_last_call_event(char *out, size_t size, uint32_t *age_ms) {
  snprintf(out, size, "%s", s_call_event);
  if (age_ms)
    *age_ms = s_call_event_us ? (uint32_t)((now_us() - s_call_event_us) / 1000) : 0;
}

void a9g_call_end_reason(char *out, size_t size) {
  char resp[160];
  out[0] = '\0';
  if (!a9g_send_at("AT+CEER", resp, sizeof(resp), 2000))
    return;
  const char *tag = strstr(resp, "+CEER:");
  const char *src = tag ? tag + 6 : resp;
  while (*src == ' ')
    src++;
  size_t n = 0;
  while (*src && *src != '\r' && *src != '\n' && n < size - 1)
    out[n++] = *src++;
  out[n] = '\0';
  if (strncmp(out, "OK", 2) == 0 || strncmp(out, "ERROR", 5) == 0)
    out[0] = '\0';
}

static void rx_task(void *arg) {
  (void)arg;

  static const char NMEA_PREFIX[] = "+GPSRD:$";
  const size_t prefix_len = sizeof(NMEA_PREFIX) - 1;

  uint8_t chunk[128];
  char nmea[200];
  size_t nmea_len = 0;
  char head[sizeof(NMEA_PREFIX)];
  size_t head_len = 0;
  char at_line[64];          // current reply line, for call events
  size_t at_len = 0;
  enum { LINE_START, LINE_HEAD, LINE_AT, LINE_NMEA } state = LINE_START;

  while (1) {
    int n = uart_read_bytes(A9G_UART_PORT, chunk, sizeof(chunk), pdMS_TO_TICKS(20));
    for (int i = 0; i < n; i++) {
      uint8_t b = chunk[i];
      bool eol = (b == '\r' || b == '\n');

      switch (state) {
      case LINE_START:
      case LINE_HEAD:
        if (eol) {
          // A short line that never became NMEA (e.g. "OK") is a reply.
          if (head_len > 0)
            xStreamBufferSend(s_at_rx, head, head_len, 0);
          xStreamBufferSend(s_at_rx, &b, 1, 0);
          head_len = 0;
          state = LINE_START;
        } else if (state == LINE_START && b == '$') {
          nmea_len = 0;
          nmea[nmea_len++] = (char)b;
          state = LINE_NMEA;
        } else if (state == LINE_START && (b == '>' || b == ' ')) {
          // The SMS prompt "> " has no line end; NMEA may follow on the
          // same line, so the prompt ends the line itself.
          xStreamBufferSend(s_at_rx, &b, 1, 0);
        } else {
          head[head_len++] = (char)b;
          if (memcmp(head, NMEA_PREFIX, head_len) != 0) {
            xStreamBufferSend(s_at_rx, head, head_len, 0);
            memcpy(at_line, head, head_len);
            at_len = head_len;
            head_len = 0;
            state = LINE_AT;
          } else if (head_len == prefix_len) {
            head_len = 0;
            nmea_len = 0;
            nmea[nmea_len++] = '$';
            state = LINE_NMEA;
          } else {
            state = LINE_HEAD;
          }
        }
        break;

      case LINE_AT:
        xStreamBufferSend(s_at_rx, &b, 1, 0);
        if (!eol && at_len < sizeof(at_line) - 1)
          at_line[at_len++] = (char)b;
        if (eol) {
          at_line[at_len] = '\0';
          note_call_event(at_line);
          at_len = 0;
          state = LINE_START;
        }
        break;

      case LINE_NMEA:
        if (eol) {
          nmea[nmea_len] = '\0';
          gnss_feed_line(nmea);
          nmea_len = 0;
          state = LINE_START;
        } else if (nmea_len < sizeof(nmea) - 1) {
          nmea[nmea_len++] = (char)b;
        }
        break;
      }
    }
  }
}

static void rx_start(void) {
  if (s_at_rx != NULL)
    return;
  s_at_rx = xStreamBufferCreate(AT_RX_BUFFER_SIZE, 1);
  s_epoch_lock = xSemaphoreCreateMutex();
  epoch_reset(&s_epoch_acc);
  epoch_reset(&s_epoch_pub);
  xTaskCreate(rx_task, "a9g_rx", RX_TASK_STACK, NULL, RX_TASK_PRIORITY, NULL);
}

bool a9g_gnss_stream_start(void) {
  char resp[64];
  bool ok = a9g_send_at("AT+GPSRD=1", resp, sizeof(resp), 2000) && response_has_ok(resp);
  ESP_LOGI(TAG, "GNSS stream (1 Hz NMEA) %s.", ok ? "started" : "start failed");
  return ok;
}

bool a9g_gnss_streaming(uint32_t within_ms) {
  int64_t last = s_last_nmea_us;
  return last != 0 && (now_us() - last) <= (int64_t)within_ms * 1000;
}

bool a9g_gnss_latest(a9g_nmea_t *out, uint32_t *seq) {
  if (out == NULL || seq == NULL || s_epoch_lock == NULL)
    return false;

  bool fresh = false;
  xSemaphoreTake(s_epoch_lock, portMAX_DELAY);
  if (s_epoch_seq != *seq) {
    *out = s_epoch_pub;
    *seq = s_epoch_seq;
    fresh = true;
  }
  xSemaphoreGive(s_epoch_lock);
  return fresh;
}
