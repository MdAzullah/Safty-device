#include "device_state.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "pins_config.h"

static const char *TAG = "STATE";

static SemaphoreHandle_t s_lock = NULL;
static device_state_t s_state;

// Position filter (one state for both axes, in metres): estimate variance,
// time of the last update, and consecutive gated-out fixes.
static double s_est_var = 0.0;
static int64_t s_est_ms = 0;
static int s_outliers = 0;

// Movement check for the speed: the filtered position must leave a small
// circle around an anchor point within GPS_STILL_WINDOW_MS, otherwise the
// receiver's speed is GNSS noise and the device is still.
static double s_anchor_lat = 0.0;
static double s_anchor_lon = 0.0;
static int64_t s_anchor_ms = 0;
static bool s_still = true;
static double s_speed_smooth = 0.0;

static void lock(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
}

static void unlock(void)
{
    xSemaphoreGive(s_lock);
}

int64_t device_uptime_ms(void)
{
    return esp_timer_get_time() / 1000;
}

void device_state_init(void)
{
    if (s_lock == NULL)
    {
        s_lock = xSemaphoreCreateMutex();
    }

    memset(&s_state, 0, sizeof(s_state));
    s_state.gsm_csq = -1;
    s_state.battery_pct = -1;
    s_state.battery_mv = -1;
    s_state.course_deg = -1.0;
    s_state.satellites = -1;
    s_state.sats_in_view = -1;
    s_state.hdop = -1.0;
    s_state.accuracy_m = -1.0;
    s_state.battery_modem_pct = -1;
    s_state.battery_external = -1;
    s_state.reset_reason = "unknown";
}

void device_state_snapshot(device_state_t *out)
{
    if (out == NULL)
        return;

    lock();
    *out = s_state;
    unlock();
}

double device_distance_m(double lat1, double lon1, double lat2, double lon2)
{
    const double r = 6371000.0;
    const double to_rad = M_PI / 180.0;

    double dlat = (lat2 - lat1) * to_rad;
    double dlon = (lon2 - lon1) * to_rad;
    double a = sin(dlat / 2) * sin(dlat / 2) +
               cos(lat1 * to_rad) * cos(lat2 * to_rad) *
               sin(dlon / 2) * sin(dlon / 2);

    return 2.0 * r * atan2(sqrt(a), sqrt(1.0 - a));
}

bool device_state_record_fix(double lat, double lon, const gps_fix_extra_t *extra)
{
    int64_t now = device_uptime_ms();

    lock();

    double derived_kmh = -1.0;

    if (s_state.has_location)
    {
        int64_t dt_ms = now - s_state.fix_time_ms;

        // Only compare with a recent fix; a long gap says nothing about
        // current speed and legitimately allows a large jump.
        if (dt_ms >= 1000 && dt_ms <= GPS_FIX_STALE_MS)
        {
            double dist = device_distance_m(s_state.latitude, s_state.longitude, lat, lon);
            double kmh = (dist / ((double)dt_ms / 1000.0)) * 3.6;

            if (kmh > GPS_MAX_PLAUSIBLE_KMH)
            {
                unlock();
                ESP_LOGW(TAG, "GPS fix rejected: %.0f m jump in %lld ms", dist, dt_ms);
                return false;
            }

            derived_kmh = (dist < GPS_JITTER_DISTANCE_M) ? 0.0 : kmh;
        }
    }

    // ---- Position filter -------------------------------------------
    double hdop = (extra != NULL) ? extra->hdop : -1.0;
    double sigma = (hdop > 0.0) ? fmax(3.0, hdop * GPS_UERE_M) : 15.0;
    double meas_var = sigma * sigma;
    double out_lat = lat;
    double out_lon = lon;
    bool use_fix = true;

    if (!s_state.has_location || s_est_ms == 0 || (now - s_est_ms) > GPS_FIX_STALE_MS)
    {
        s_est_var = meas_var; // (re)start from this fix
        s_outliers = 0;
    }
    else
    {
        double dt = (double)(now - s_est_ms) / 1000.0;
        double v = GPS_FILTER_MIN_SPEED_MPS;
        if (extra != NULL && extra->speed_kmh >= 0.0)
            v = fmax(v, extra->speed_kmh / 3.6);
        else
            v = fmax(v, 2.0); // speed unknown: allow walking pace
        s_est_var += (v * dt) * (v * dt);

        double d = device_distance_m(s_state.latitude, s_state.longitude, lat, lon);
        double gate = 4.0 * sqrt(s_est_var + meas_var);

        if (d > gate && s_outliers == 0)
        {
            // One fix far outside the expected error: hold the estimate. A
            // second one in a row is real movement and is accepted.
            s_outliers = 1;
            use_fix = false;
            out_lat = s_state.latitude;
            out_lon = s_state.longitude;
        }
        else
        {
            if (d > gate)
                s_est_var = meas_var; // confirmed move: jump to it
            s_outliers = 0;
            double k = s_est_var / (s_est_var + meas_var);
            out_lat = s_state.latitude + k * (lat - s_state.latitude);
            out_lon = s_state.longitude + k * (lon - s_state.longitude);
            s_est_var = (1.0 - k) * s_est_var;
        }
    }
    s_est_ms = now;

    if (!use_fix)
    {
        derived_kmh = -1.0; // the jump that was held back is not a speed
    }
    else if (s_state.has_location && derived_kmh >= 0.0)
    {
        // Speed from the filtered positions (less jitter than raw fixes).
        int64_t dt_ms = now - s_state.fix_time_ms;
        double dist = device_distance_m(s_state.latitude, s_state.longitude, out_lat, out_lon);
        derived_kmh = (dist < GPS_JITTER_DISTANCE_M) ? 0.0 : (dist / ((double)dt_ms / 1000.0)) * 3.6;
    }

    // ---- Speed ---------------------------------------------------
    // Moving or still: did the filtered position leave the anchor circle
    // within the window? (At 1 Hz, per-fix distances are too small to judge.)
    if (s_anchor_ms == 0 || (now - s_anchor_ms) > GPS_FIX_STALE_MS)
    {
        s_anchor_lat = out_lat;
        s_anchor_lon = out_lon;
        s_anchor_ms = now;
    }
    else
    {
        double moved = device_distance_m(s_anchor_lat, s_anchor_lon, out_lat, out_lon);
        if (moved >= GPS_STILL_RADIUS_M)
        {
            if (s_still && (now - s_anchor_ms) > 0)
            {
                // Speed over the window when movement starts (no receiver speed).
                derived_kmh = moved / ((double)(now - s_anchor_ms) / 1000.0) * 3.6;
            }
            s_still = false;
            s_anchor_lat = out_lat;
            s_anchor_lon = out_lon;
            s_anchor_ms = now;
        }
        else if ((now - s_anchor_ms) >= GPS_STILL_WINDOW_MS)
        {
            s_still = true;
            s_anchor_ms = now; // keep checking in fresh windows
            s_anchor_lat = out_lat;
            s_anchor_lon = out_lon;
        }
    }

    // Receiver-reported speed is preferred over the derived estimate.
    double speed = -1.0;
    if (extra != NULL && extra->speed_kmh >= 0.0)
        speed = extra->speed_kmh;
    else if (derived_kmh >= 0.0)
        speed = derived_kmh;

    if (speed >= 0.0)
    {
        // GNSS reports 0.2-3 km/h of noise when still: below the threshold,
        // or without real displacement, the device is not moving.
        if (speed < GPS_STILL_KMH || s_still)
            speed = 0.0;
        // Light smoothing (about 2 s at 1 Hz) without lagging a real stop.
        s_speed_smooth = (speed == 0.0) ? 0.0 : 0.5 * s_speed_smooth + 0.5 * speed;
        s_state.speed_kmh = s_speed_smooth;
        s_state.speed_valid = true;
    }
    else
    {
        s_state.speed_valid = false;
    }

    s_state.course_deg = (extra != NULL) ? extra->course_deg : -1.0;
    s_state.satellites = (extra != NULL) ? extra->satellites : -1;
    s_state.sats_in_view = (extra != NULL) ? extra->sats_in_view : -1;
    s_state.fix_dim = (extra != NULL) ? extra->fix_dim : 0;
    s_state.hdop = hdop;
    s_state.accuracy_m = sqrt(s_est_var);

    s_state.latitude = out_lat;
    s_state.longitude = out_lon;
    s_state.fix_time_ms = now;
    s_state.has_location = true;
    uint32_t seq = ++s_state.fix_seq;

    unlock();

    ESP_LOGI(TAG, "GPS fix #%lu: %.7f, %.7f (raw %.7f, %.7f, ±%.0f m, %.1f km/h%s%s)",
             (unsigned long)seq, out_lat, out_lon, lat, lon, sqrt(s_est_var),
             s_state.speed_valid ? s_state.speed_kmh : -1.0,
             (extra != NULL && extra->speed_kmh >= 0.0) ? "" : " derived",
             use_fix ? "" : ", held: outlier");
    return true;
}

void device_state_set_gnss(const gnss_detail_t *gnss)
{
    if (gnss == NULL)
        return;
    lock();
    s_state.gnss = *gnss;
    s_state.gnss_known = true;
    unlock();
}

void device_state_set_cell(int mcc, int mnc, int lac, int cid)
{
    lock();
    s_state.cell_mcc = mcc;
    s_state.cell_mnc = mnc;
    s_state.cell_lac = lac;
    s_state.cell_cid = cid;
    unlock();
}

void device_state_set_gps_quality(int satellites, int sats_in_view, double hdop)
{
    lock();
    s_state.satellites = satellites;
    s_state.sats_in_view = sats_in_view;
    s_state.hdop = hdop;
    unlock();
}

void device_state_set_boot_info(uint32_t boot_count, const char *reset_reason)
{
    lock();
    s_state.boot_count = boot_count;
    s_state.reset_reason = reset_reason;
    unlock();
}

bool device_state_fix_is_fresh(const device_state_t *state, int64_t now_ms)
{
    return state != NULL &&
           state->has_location &&
           (now_ms - state->fix_time_ms) <= GPS_FIX_STALE_MS;
}

void device_state_set_modem(bool responding)
{
    lock();
    s_state.modem_responding = responding;
    if (!responding)
    {
        // Values reported by an unresponsive modem are no longer current.
        s_state.gps_enabled = false;
        s_state.sim_ready = false;
        s_state.gsm_registered = false;
        s_state.gsm_csq = -1;
    }
    unlock();
}

void device_state_set_gps_enabled(bool enabled)
{
    lock();
    s_state.gps_enabled = enabled;
    unlock();
}

void device_state_set_cellular(bool sim_ready, const char *sim_status, bool registered, int csq)
{
    lock();
    s_state.sim_ready = sim_ready;
    snprintf(s_state.sim_status, sizeof(s_state.sim_status), "%s", sim_status ? sim_status : "");
    s_state.gsm_registered = registered;
    s_state.gsm_csq = csq;
    unlock();
}

void device_state_set_battery(int pct, int mv, int modem_pct, int external, bool absent, bool low)
{
    lock();
    s_state.battery_pct = pct;
    s_state.battery_mv = mv;
    s_state.battery_modem_pct = modem_pct;
    s_state.battery_external = external;
    s_state.battery_absent = absent;
    s_state.battery_low = low;
    unlock();
}

void device_state_set_wifi(bool connected, int rssi)
{
    lock();
    s_state.wifi_connected = connected;
    s_state.wifi_rssi = connected ? rssi : 0;
    unlock();
}

void device_state_mark_cloud_ok(void)
{
    int64_t now = device_uptime_ms();
    lock();
    s_state.last_cloud_ok_ms = now;
    unlock();
}

void device_state_set_sos_active(bool active)
{
    lock();
    s_state.sos_active = active;
    unlock();
}
