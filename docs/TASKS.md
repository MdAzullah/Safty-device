# Tasks

Status legend: **Verified** = observed on the real device/Firebase/browser; **Built** = compiles/tests pass but not observed on hardware; **Open** = not done.
Last reviewed: 2026-11-26 (firmware 1.3.1 flashed; GPS verified outdoors; SIM registered; SOS/SMS/call/geofence not yet tested on 1.3.x).

## Known issues (open)

| # | Issue | Evidence / notes |
|---|---|---|
| K2 | **Security: any signed-in user can read device data, and device writes are open.** | Rules are the development rules from `USER_GUIDE.md`. Unknown whether Firebase Auth self sign-up is enabled. See S1–S3. |
| K3 | **Credentials were shared in plain text** during development (guardian password, Wi-Fi password). | Rotate both. |
| K4 | `history` retention runs only when a guardian opens the dashboard (no server job). | Settings → Keep location history (default 30 days). |
| K5 | TLS root "GlobalSign Root CA" (added manually) **expires 2028-01-28**. | Replace/extend `firmware/certs/firebase_extra_roots.pem` before then. |
| K6 | All work since commit `5da2126` is **uncommitted**. | See `docs/CHANGELOG.md` → Unreleased. |
| K7 | An old hand-entered sample record (New Delhi, 2025-02-28) may remain in `history`. | Delete it in the Firebase console if it appears on the trail. |
| K8 | Safe zones need a public read rule on `devices/beacon-01/geofences` for the unauthenticated device. | Exposes zone centres (home). Without the rule, only the open dashboard checks zones (no SMS). Fixed by S2. |
| K10 | The buzzer type (active/passive) on GPIO 23 is not confirmed. | Default is active; set `BUZZER_PASSIVE 1` if it only clicks. |
| K13 | This A9G answers `AT+CBC?` with status 1 (external power) and 85 % but no usable voltage (2026-11-26). | The % then falls back to the modem's own estimate (median-filtered); voltage-based accuracy needs a CBC voltage or an ESP32 ADC divider on the battery (R6). |
| K12 | Battery % accuracy depends on how the battery is wired to the A9G (VBAT) and on CBC status codes, both unverified. | Compare `batteryMv` with a multimeter on the cell; with USB/no battery the reading is the supply rail. |

## Done

| Item | Status |
|---|---|
| Wi-Fi + HTTPS uploads to Firebase (after adding the GlobalSign root) | Verified (`PUT live -> 204`) |
| Heartbeat independent of GPS/SIM/modem; Offline shown when device powers off | Verified (fw 1.1: ~45 s) |
| Firmware 1.2.0 running on the device with diagnostics (`diag`), `simStatus` | Verified (Firebase) |
| Airtel SIM detected on 1.3.1 (READY, registered, CSQ 21–25) | Verified (serial, 2026-11-26) |
| Leftover NMEA no longer corrupts AT replies (false "SIM not ready") | Verified (serial, 2026-11-26): SIM stayed READY over 2 min of polling with GPS streaming |
| SIM detection fix (`+CPIN:READY` without space); Airtel SIM READY and registered, CSQ 21 | Verified (Firebase) |
| GPS fix with speed reported to the dashboard; history points written | Verified (Firebase) |
| Website sign-in, live data display, auth-gated listeners | Verified by user |
| Website redesign (light/dark, phone layout, SOS banner) | Verified in headless browser (`?demo`) |
| 5 s heartbeat; Delayed at 9 s / Offline at 15 s with exact timers | Built (logic unit-checked in Node; not timed on hardware) |
| SOS button (1 s long press) triggers the SOS sequence on hardware | Verified (user test, 2026-10-28) |
| SOS UART pre-emption, immediate SOS completion update | Built (not individually checked) |
| GPS location on hardware | Verified (user test, 2026-10-28) |
| NMEA speed/satellites/HDOP with `AT+LOCATION` fallback | Built (which path is active on this A9G is unknown; check boot log) |
| Upload retry, Wi-Fi back-off/DHCP recovery, power save off | Built |
| Task watchdog, stall restart, combined live+history PATCH | Built |
| SMS and voice call to `PARENT_NUMBER` (Airtel SIM) | Verified (user test, 2026-10-28) |
| Firmware 1.3: faster SOS (recent fix, 4 s GPS window, one-segment SMS, SMS → call → second SMS) | Built (`idf.py build`, no warnings); not flashed |
| SOS call tracking via `AT+CLCC`, second-guardian call, call progress in `sos_alert` | Built; depends on K9 |
| Buzzer patterns on GPIO 23 (non-blocking task) | Built; depends on K10 |
| Safe zones on the device (NVS, exit/return SMS, `geofence_alert`/`geofence_events`, `live.geofence`) | Built; needs the K8 rule |
| Faster reconnect (5 s back-off cap, cached Wi-Fi channel), online timing in `diag` | Verified (serial, 2026-11-26): joined AP 1.0 s after boot on the cached channel, first `PUT live -> 204` 5.1 s after boot; DHCP took ~3.5 s of that |
| Denied `GET geofences` reported once as 401, zones marked unavailable | Verified (serial, 2026-11-26) |
| A9G bring-up on 1.3 (AT OK 4.0 s after boot, GPS enabled, NMEA stream in use), missing SIM reported as `NO SIM` → "No SIM" | Verified (serial, 2026-11-26; A9G was unpowered in the first test) |
| Website: place names, safe-zones panel and banner, SOS call progress, browser alerts | Verified in headless Edge with `?demo` (desktop and 390 px); live Firebase paths not yet exercised |
| Circle (resize handle) and polygon safe zones on the website | Verified in headless Edge with `?demo` (mouse drag/click, save, edit, shape switch, crossing-edge check); geometry unit-checked in Node |
| Firmware 1.6.0: speed fix, location engine, device sign-in, cell info, scan cadence | Speed when still verified (76/76 at 0.0 km/h); cell info parsed; sign-in awaits owner setup |
| Firmware 1.5.0: Wi-Fi scanning + WKNN places (Phase 2) | Device scan verified (11 APs, 1.9 s); dashboard matching verified in `?demo` and unit checks; real indoor recognition pending |
| Firmware 1.4.0: A9G receive router, continuous 1 Hz GNSS, adaptive uploads | Verified (serial, 2026-11-26): 66 fixes in 65 s, clean SIM/battery replies with NMEA streaming, 15 s uploads when still |
| SOS on 1.4.0 with call tracking | Verified (2026-11-26). First test: SMS 4.9 s, dial 5.0 s, `AT+CLCC` "ringing" 9.3 s, but the old guardian number's phone never rang (number format was correct; most likely blocked or diverted on that phone/line). With a new guardian number: **SMS and call received and answered** (owner), `AT+CLCC` reported the call active, the sequence finished and uploads returned to 15 s. The `AT+CEER` reason after hang-up was not captured (between log reads) |
| Dashboard Settings + Developer mode | Verified in headless Edge (`?demo`) |
| Firmware 1.3.1: GPS epoch averaging + position filter, satellites in view / fix type / accuracy, filtered battery %, low-battery beep | Flashed 2026-11-26. A9G sends `GNGGA GNRMC GNVTG GPGSA BDGSA GPGSV BDGSV` (GPS + BeiDou). Verified (serial, 2026-11-26, antenna outdoors): GNSS mode 2 (GPS + BeiDou); first fix 8 s after boot (warm), 6+ satellites at 29–34 dB-Hz, accuracy estimate ±8 m → ±3–4 m. Standing still for 1 min: raw wander mean 3.0 m / max 9.2 m, filtered 1.8 m / 4.9 m. Indoors the receiver saw 0 satellites |
| Polygon zones on the device (firmware) | Flashed 2026-11-26, boots cleanly; zone evaluation not tested (zones unreadable until the `geofences` read rule is added) |
| 24 h map trail and history by day (key-range queries) | Verified in `?demo`; the Firebase key-range query is not yet exercised against the real database |

## Backlog

### Security (do first)
- **S1** Disable Firebase Auth sign-up; restrict reads to an allow-list (e.g. `devices/beacon-01/guardians/<uid>: true`).
- **S2** Device authentication: dedicated Firebase account, refresh token in NVS, `?auth=` on requests; rules allow writes only from that UID.
- **S3** Rule validation (types, coordinate ranges, server timestamps, append-only history, guardians may change only `sos_alert/active` and `acknowledgedAt`).
- **S4** Wi-Fi provisioning (BLE/SoftAP) instead of compiled credentials; flash encryption + Secure Boot v2 on the final board (irreversible eFuses).
- **S5** Host on Firebase Hosting (HTTPS); restrict the API key by HTTP referrer; App Check.
- **S6** Add GTS Root R1–R4 alongside GlobalSign; alert on certificate failures.
- **S8** History retention (scheduled cleanup or device-side cap); "clear my location" for guardians.

### Reliability
- **R2** Buffer GPS points while offline and upload in a batch after reconnect.
- **R3** Cellular data fallback (A9G as PPP modem via `esp_modem`), needs SIM/APN testing.
- **R5** Persist pending SOS across reboot; let guardian acknowledgement reach the device; hang up / keep button responsive during the 25 s call hold.
- **R6** Dedicated A9G power supply; ESP32 ADC battery measurement; low-battery alert; deep sleep when stationary.
- **R7** OTA updates (two-slot partition table, signed images, rollback).
- **R8** Multiple saved Wi-Fi networks; setup mode.
- **R9** Push notifications (FCM) for SOS/offline/safe-zone exit to a closed browser or phone; installable PWA. (Browser notifications while the tab is open: done.)
- **R11** Safe zones: schedules (school hours), per-zone "notify on arrival". (Polygon zones: done.)
- **R12** TLS session resumption (`CONFIG_ESP_TLS_CLIENT_SESSION_TICKETS`) to shorten reconnect handshakes; measure with `diag.linkOnlineMs` first.
- **R10** Automated tests: host-side unit tests for NMEA/JSON/SIM parsers; a repo test script for `liveDataService.js`; 24 h soak test; scripted fault checklist.

### Housekeeping
- Remove or archive legacy `website/prompt.txt` and `website/data/mock-locations.json` (not used by the app).
- Decide whether `firmware/platformio.ini` is still supported (builds are done with ESP-IDF directly; PlatformIO build is unverified).
