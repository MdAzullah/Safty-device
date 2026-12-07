# Capability report — hybrid location tracking on the current hardware

Date: 2026-11-26. Hardware: ESP32 DevKit (4 MB) + AI-Thinker A9G board, Airtel SIM, external GNSS antenna. No hardware changes are assumed.

Every A9G entry below was **verified on this device** with the read-only probe `a9g_capability_probe()` (query `?` / test `=?` commands only; runs once per firmware version, log tag `A9G` lines `CAP …`). "Unverified" means not yet observed working.

## 1. A9G module

| Item | Probe result | Meaning for the project |
|---|---|---|
| Firmware | `ATI` → `Ai_Thinker_Co._Ltd. A9/A9G V02.02.20190915R` | Fixed module firmware; no update path assumed |
| GNSS systems | `AT+GPSMD=?` → `(1,2)`; `AT+GPSMD?` → mode **2** (GPS + BeiDou) | GPS + BeiDou is the maximum. **No GLONASS/Galileo** |
| NMEA stream | `AT+GPSRD=?` → `(0-3600)` (seconds) | **1 Hz is the fastest** update rate |
| GNSS low power | `AT+GPSLP?` → `0` | Available for a later battery phase |
| AGPS | `AT+AGPS=?` → `(0,1)`, currently `0` | Supported by the command set; needs GPRS data. **Unverified** that the vendor AGPS server answers |
| Cell (LBS) location | `AT+LOCATION=?` → `(1,2)` (1 = network/LBS) | Needs GPRS data. **Unverified** |
| Cell information | `AT+CCED=?` → `(0,1),(1,2,8)` | Serving/neighbour cell (MCC, MNC, LAC, CI) and RSSI can be read |
| GPRS | `AT+CGATT?` → attached; `AT+CGREG?` → `0,5` (registered); `AT+CGACT?` → `0,0` (no context active) | Data bearer available. **A data plan on the SIM is not verified** |
| TCP/UDP stack | `AT+CIPSTART=?` → TCP, UDP | Plain sockets only; **no TLS command observed** → HTTPS must be done by the ESP32 (PPP) |
| HTTP | `AT+HTTPGET=?` → `+CME ERROR: 53` | Built-in HTTP not usable this way |
| CMUX | `AT+CMUX=?` → supported parameters | Multiplexing (data + AT + NMEA on one UART) **possible in principle; untested** |
| PPP | not probed (needs `ATD*99#` with an active data plan) | **Unverified** |
| UART baud | `AT+IPR?` → 9600; `AT+IPR=?` → up to 921600 | Higher rates possible; 9600 is sufficient for 1 Hz NMEA + AT today |
| Operator | `AT+COPS?` → `40410` (Airtel, Delhi), 2G | 2G only (A9G is GSM/GPRS) |
| GAGAN / SBAS | no AT command exposed; GNSS chip commands not reachable through the A9G AT interface | **Not available as far as verified**; not implemented |

## 2. ESP32

| Item | Status |
|---|---|
| Wi-Fi station + HTTPS (certificate bundle) | Working (Firebase uploads) |
| Wi-Fi scan (BSSID, RSSI, channel) | Supported by ESP-IDF `esp_wifi_scan_start`; scanning while connected briefly leaves the AP channel (~100-150 ms per channel). **Not implemented yet** |
| PPP over UART | ESP-IDF `esp_netif` PPP + `esp_modem` component (Espressif, managed component) — **new dependency, needs approval** |
| Free flash | ~32 % of the 1.5 MB app partition |

## 3. Existing system analysis (before Phase 1)

| Area | Finding | Status |
|---|---|---|
| GNSS acquisition | Polled: `AT+GPSRD=1` for 3.2 s every 5 s, under the UART lock | **Fixed in 1.4.0** (continuous 1 Hz stream) |
| UART sharing | NMEA arriving after the window (and prefixed `+GPSRD:$…`) corrupted AT replies → false "SIM not ready" | **Fixed in 1.4.0** (central receive router) |
| Upload latency | Fixed 5 s heartbeat → map up to ~10 s behind | **Improved in 1.4.0** (2 s moving, immediate upload after 15 m) |
| History volume | One point per 15 s for every fix | **Improved**: points by distance (10 m), or every 5 min still |
| Blocking calls | SOS sequence runs modem commands in `safety_task` (by design, SOS owns the modem); background commands are pre-empted | Kept |
| Live uplink | Wi-Fi only; no data away from Wi-Fi | Phase 4 (needs data plan + approval) |
| Device authentication | Device writes unauthenticated; geofence read rule public | Phase 6 (security) |
| Battery voltage | A9G reports no CBC voltage on this board; % is the modem's estimate | Hardware limit (ADC divider would be a hardware change) |

## 4. Hardware limitations (cannot be removed by software)

- **GNSS does not work indoors** (0 satellites measured indoors on this device). Indoor position must come from Wi-Fi (or cell, km-level).
- **GPS + BeiDou only**, 1 Hz maximum.
- **Live tracking away from Wi-Fi requires mobile data** (2G GPRS, tens of kbit/s). No data plan → SMS only.
- **2G voice calls suspend GPRS** (class-B device): uploads pause during an SOS call and resume afterwards.
- **Battery %** cannot be voltage-accurate without a measured voltage (A9G does not report it here).

## 5. Services that need approval (cost or account)

| Need | Option | Why approval |
|---|---|---|
| Online Wi-Fi geolocation | Google Geolocation API | Paid beyond free usage; API key must live on a server |
| Server for API keys | Firebase Cloud Functions | Requires the paid Blaze plan |
| Cellular geolocation | Google Geolocation API (cell towers) or Unwired Labs / OpenCelliD | Account/key, usage limits |
| PPP | `esp_modem` component | New dependency (rule 7) |
| Mobile data | Airtel data pack | SIM cost |
