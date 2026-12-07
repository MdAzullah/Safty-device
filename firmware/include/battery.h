#pragma once

#include <stdbool.h>
#include <stdint.h>

// =========================================================
// Battery — steady, voltage-based charge level
//
// The A9G's AT+CBC reading jumps with every GSM transmit burst. Readings
// are median-filtered and smoothed, and the percentage comes from a Li-ion
// discharge curve of the filtered voltage (the modem's own estimate is
// kept for diagnostics and used only when it reports no voltage).
// =========================================================

// Feed one AT+CBC poll (ok = false when the modem gave no answer) and
// publish the result to device_state.
void battery_update(bool ok, int modem_pct, int voltage_mv, int bcs);

// True when a low-battery reminder beep is due (low and not charging);
// repeats every BATTERY_LOW_REMIND_MS, or BATTERY_CRITICAL_REMIND_MS at or
// below BATTERY_CRITICAL_PCT.
bool battery_reminder_due(int64_t now_ms);
