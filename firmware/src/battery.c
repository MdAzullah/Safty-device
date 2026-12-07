#include "battery.h"

#include <stdlib.h>
#include <string.h>

#include "esp_log.h"

#include "device_state.h"
#include "pins_config.h"

static const char *TAG = "BATTERY";

#define BATTERY_MEDIAN_SAMPLES 5

// Resting voltage of a single Li-ion/LiPo cell against charge (mV, %).
// Typical values; a cell under load reads slightly lower.
static const int CURVE[][2] = {
    {4200, 100}, {4150, 95}, {4110, 90}, {4080, 85}, {4020, 80}, {3980, 75},
    {3950, 70},  {3910, 65}, {3870, 60}, {3850, 55}, {3840, 50}, {3820, 45},
    {3800, 40},  {3790, 35}, {3770, 30}, {3750, 25}, {3730, 20}, {3710, 15},
    {3690, 10},  {3610, 5},  {3300, 0},
};

static int s_mv_samples[BATTERY_MEDIAN_SAMPLES];
static int s_pct_samples[BATTERY_MEDIAN_SAMPLES];
static int s_count = 0;
static int s_next = 0;
static double s_filtered_mv = -1.0;
static int s_display_pct = -1;
static bool s_low = false;
static int64_t s_last_reminder_ms = 0;

static int compare_int(const void *a, const void *b)
{
    return *(const int *)a - *(const int *)b;
}

// Median of the valid (> 0 / >= 0) entries; -1 when there are none.
static int median(const int *values, int count, bool allow_zero)
{
    int sorted[BATTERY_MEDIAN_SAMPLES];
    int n = 0;
    for (int i = 0; i < count; i++)
    {
        if (values[i] > 0 || (allow_zero && values[i] == 0))
            sorted[n++] = values[i];
    }
    if (n == 0)
        return -1;
    qsort(sorted, (size_t)n, sizeof(int), compare_int);
    return sorted[n / 2];
}

static int pct_from_mv(double mv)
{
    const int rows = sizeof(CURVE) / sizeof(CURVE[0]);
    if (mv >= CURVE[0][0])
        return 100;
    for (int i = 1; i < rows; i++)
    {
        if (mv >= CURVE[i][0])
        {
            double span = CURVE[i - 1][0] - CURVE[i][0];
            double frac = (mv - CURVE[i][0]) / span;
            return CURVE[i][1] + (int)(frac * (CURVE[i - 1][1] - CURVE[i][1]) + 0.5);
        }
    }
    return 0;
}

void battery_update(bool ok, int modem_pct, int voltage_mv, int bcs)
{
    if (!ok)
    {
        // No answer: unknown, never a fake value. Keep the filter history.
        device_state_set_battery(-1, -1, -1, -1, false, false);
        return;
    }

    bool absent = (bcs == 2);
    int external = (bcs == 1) ? 1 : (bcs == 0 || bcs == 3) ? 0 : -1;

    // Plausible single-cell voltages only (the A9G reports 0 or junk
    // without a battery on some boards).
    int mv = (voltage_mv >= 2800 && voltage_mv <= 4500) ? voltage_mv : -1;

    s_mv_samples[s_next] = mv;
    s_pct_samples[s_next] = modem_pct;
    s_next = (s_next + 1) % BATTERY_MEDIAN_SAMPLES;
    if (s_count < BATTERY_MEDIAN_SAMPLES)
        s_count++;

    int mv_median = median(s_mv_samples, s_count, false);
    int pct;

    if (mv_median > 0)
    {
        s_filtered_mv = (s_filtered_mv < 0.0) ? mv_median : s_filtered_mv + 0.3 * (mv_median - s_filtered_mv);
        pct = pct_from_mv(s_filtered_mv);
    }
    else
    {
        s_filtered_mv = -1.0;
        pct = median(s_pct_samples, s_count, true);
    }

    // On battery the level only goes down; a rise of a few percent is a
    // transmit dip recovering, not charge. Larger rises (charger) pass.
    if (s_display_pct >= 0 && pct >= 0 && external != 1 && pct > s_display_pct && pct - s_display_pct <= 3)
    {
        pct = s_display_pct;
    }

    if (pct != s_display_pct)
    {
        ESP_LOGI(TAG, "Battery %d%% (%.2f V filtered, modem %d%%, %s)",
                 pct, s_filtered_mv > 0.0 ? s_filtered_mv / 1000.0 : 0.0, modem_pct,
                 absent ? "no battery" : external == 1 ? "external power" : external == 0 ? "on battery" : "source unknown");
    }
    s_display_pct = pct;

    if (absent || external == 1 || pct < 0)
        s_low = false;
    else if (pct <= BATTERY_LOW_PCT)
        s_low = true;
    else if (pct >= BATTERY_LOW_PCT + 3)
        s_low = false;

    device_state_set_battery(absent ? -1 : pct,
                             s_filtered_mv > 0.0 ? (int)(s_filtered_mv + 0.5) : -1,
                             modem_pct, external, absent, s_low);
}

bool battery_reminder_due(int64_t now_ms)
{
    if (!s_low)
    {
        s_last_reminder_ms = 0;
        return false;
    }

    int64_t interval = (s_display_pct <= BATTERY_CRITICAL_PCT) ? BATTERY_CRITICAL_REMIND_MS : BATTERY_LOW_REMIND_MS;
    if (s_last_reminder_ms != 0 && now_ms - s_last_reminder_ms < interval)
        return false;

    s_last_reminder_ms = now_ms;
    ESP_LOGW(TAG, "Low battery (%d%%): reminder beep", s_display_pct);
    return true;
}
