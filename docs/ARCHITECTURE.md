# Architecture

```
 SOS button ─┐                          ┌──────────────── Firebase ────────────────┐
 LED/buzzer ─┤   ESP32 (firmware 1.3)   │  Realtime Database   Authentication       │
             │ ┌──────────────────────┐ │  devices/<id>/live    (Email/Password)    │
 A9G (UART2)─┼─┤ modem_task  (prio 3) │ │  devices/<id>/history                     │
  GPS, GSM   │ │ safety_task (prio 10)│ │  devices/<id>/sos_alert                   │
             │ │ cloud_task  (prio 4) ├─┼─► HTTPS REST (Wi-Fi) ─►                    │
             │ └──────────────────────┘ │  guardians/<uid>/location                 │
             └─ SMS / voice call (2G)   └───────────────────────▲──────────────────┘
                                                                 │ Web SDK (signed in)
                                              Website (Leaflet dashboard, browser)
```

## Firmware (`firmware/`)

### Tasks

| Task | File | Priority | Responsibility |
|---|---|---|---|
| `safety_task` | `src/main.c` | 10 | Polls the SOS button every 50 ms (long-press detection), runs the SOS state machine (including call monitoring), drives the status LED. Never does network I/O. |
| `buzzer_task` | `src/buzzer.c` | 6 | Plays sound patterns from a queue; callers never wait. SOS patterns outrank status patterns. |
| `cloud_task` | `src/cloud_sync.c` | 4 | Wi-Fi supervision (cached channel), SNTP, persistent HTTPS connection to Firebase, heartbeat, history, SOS delivery/retry, safe-zone download and event upload, stall restart. Subscribed to the task watchdog. |
| (in `cloud_task`) | `src/cloud_sync.c` + `src/wifi_locator.c` | 4 | 1.5.0+: Wi-Fi scan every 15 s without GNSS fix / 30 s with fix (never during SOS), places download every 60 s, WKNN match |
| `a9g_rx` | `src/a9g_module.c` | 7 | 1.4.0+: owns the A9G UART input. NMEA lines (`$…`, `+GPSRD:$…`) → GNSS parser, one published epoch per second; everything else (AT replies, SMS `>` prompt) → a stream buffer read by the command functions under the UART lock. |
| `modem_task` | `src/main.c` | 3 | A9G bring-up and recovery; consumes the 1 Hz GNSS epochs every pass (also during SOS, without modem commands), polls cellular every 30 s and battery every 20 s (one query per pass); evaluates safe zones on every new fix and sends their SMS. Subscribed to the task watchdog. Yields the UART during SOS (a background SMS is cut short). |

Shared state lives in `device_state.c` (mutex-protected; readers take snapshots). Safe zones live in `geofence.c` (mutex-protected, last download kept in NVS). The A9G UART is protected by a mutex in `a9g_module.c`; commands issued by the background task abort early while SOS has pre-empted it.

### SOS sequence (`main.c`, firmware 1.3)

1. Button held LOW for `SOS_LONG_PRESS_MS` (1000 ms) → alert queued to the cloud (`sos_alert` PUT, `active: true`), SOS buzzer pattern starts, LED on.
2. A fix younger than `SOS_FRESH_FIX_MS` (15 s, kept fresh by the modem task) is used at once. Otherwise up to `SOS_GPS_FIRST_WINDOW_MS` (4 s) trying `AT+LOCATION=2`.
3. SMS (one segment, ≤ 160 characters) to `PARENT_NUMBER` with the current or last known location, or "location unavailable".
4. Voice call (`ATD<number>;`). `AT+CLCC` is polled every second: ringing → answered (buzzer goes silent) → ended. Unanswered after `SOS_CALL_RING_TIMEOUT_MS` (45 s) → `ATH`, then `PARENT_NUMBER_2` is called. An answered call is ended after `SOS_CALL_MAX_MS` (10 min). If the A9G does not answer `AT+CLCC`, the call is held for `SOS_CALL_FALLBACK_HOLD_MS` (25 s) and reported as `unconfirmed`.
5. SMS to `PARENT_NUMBER_2` (if set).
6. Every step PATCHes `sos_alert` (`stage: "in_progress"`, then `"completed"`).

`SOS_CALL_FIRST 1` dials before any SMS and sends all SMS after the call. Before 1.3 the device always waited up to 10 s for GPS, sent multi-part SMS to both guardians, and then held a blind 25 s.

### Safe zones (`geofence.c`)

The cloud task GETs `geofences` 60 s apart (after the first heartbeat of a connection) and stores the JSON in NVS. The modem task evaluates every new fix with HDOP ≤ 5: inside if within any enabled zone; outside only when beyond every zone by `GEOFENCE_EXIT_MARGIN_M` (20 m) + HDOP × 5 m (15 m when unknown) for `GEOFENCE_EXIT_CONFIRM_FIXES` (2) fixes. Only inside → outside raises an alert (not the first verdict after boot or after the zones change). The exit SMS goes to `PARENT_NUMBER` at most once per `GEOFENCE_SMS_COOLDOWN_MS` (10 min); a "back inside" SMS follows only if the exit SMS was sent. Events are queued (4 slots) and uploaded when Wi-Fi is up, with `detectedAgoSec` because the upload may be late.

### Buzzer (`buzzer.c`)

`BUZZER_PIN` GPIO 23. Active buzzer (GPIO on/off) by default; `BUZZER_PASSIVE 1` drives a PWM tone with LEDC. Patterns and their meaning: `USER_GUIDE.md` §2.

### Timing constants (`include/pins_config.h`)

| Constant | Value | Purpose |
|---|---|---|
| `CLOUD_INTERVAL_MOVING/STILL/SAFE_ZONE/LOW_BATTERY_MS` | 2000 / 15000 / 30000 / 60000 | Adaptive `/live` interval (1.4.0+); an upload also happens at once after 15 m of movement (`CLOUD_UPLOAD_DISTANCE_M`) |
| `CLOUD_HISTORY_MIN_DISTANCE_M` / `_MIN_INTERVAL_MS` / `_STILL_MS` | 10 / 5000 / 300000 | History point after 10 m of movement (≥ 5 s apart), or every 5 min while still |
| `CLOUD_HISTORY_MIN_INTERVAL_MS` | 15000 | Minimum spacing of history points |
| `GPS_STREAM_STALE_MS` / `GPS_STREAM_MAX_RESTARTS` | 5000 / 3 | Restart the 1 Hz NMEA stream when silent; fall back to `AT+LOCATION` every `GPS_PERIODIC_UPDATE_MS` (5000) after 3 failed restarts |
| `GPS_FIX_STALE_MS` | 30000 | A fix older than this is "searching" |
| `CLOUD_HTTP_TIMEOUT_MS` | 8000 | HTTPS timeout (one immediate retry on transport error) |
| `WIFI_RECONNECT_MIN/MAX_BACKOFF_MS` | 1000 / 5000 | Reconnect back-off (was 30 s max before 1.3) |
| `SOS_FRESH_FIX_MS` / `SOS_GPS_FIRST_WINDOW_MS` | 15000 / 4000 | Use an existing fix this recent / otherwise wait this long |
| `SOS_CALL_POLL_MS` / `SOS_CALL_RING_TIMEOUT_MS` / `SOS_CALL_MAX_MS` | 1000 / 45000 / 600000 | Call status polling / unanswered hang-up / answered call limit |
| `GEOFENCE_REFRESH_MS` / `GEOFENCE_SMS_COOLDOWN_MS` | 60000 / 600000 | Zone download interval / minimum time between exit SMS |
| `TASK_WDT_TIMEOUT_MS` | 60000 | Task watchdog (panic → reboot) |
| `CLOUD_STALL_RESTART_MS` | 600000 | Reboot if Wi-Fi is up but nothing uploads |

### GPS

Primary (1.4.0+): continuous 1 Hz NMEA stream (`AT+GPSRD=1`, the A9G's fastest rate), separated from AT replies by `a9g_rx`; an epoch ends at RMC. Checksummed RMC/GGA/GSA/GSV are parsed; the GGA position must pass quality 1/2/4/5, ≥ 4 satellites and HDOP ≤ 8, then a position filter in `device_state_record_fix` (variance grows by (speed × dt)², minimum 0.5 m/s; measurement error HDOP × 4 m, 15 m when unknown; one outlier beyond 4σ is held back). After 3 empty reads the firmware falls back to `AT+LOCATION=2` (position only; speed derived from consecutive fixes). Fixes implying > 250 km/h are rejected; fixes with HDOP > 5 are shown live but not added to history.

### Networking and TLS

- ESP-IDF `esp_http_client` with the certificate bundle, reused keep-alive connection, `?print=silent` (204 responses).
- Firebase's chain ends at **GlobalSign Root CA**, which ESP-IDF v6 no longer ships. It is appended from `firmware/certs/firebase_extra_roots.pem` via `CONFIG_MBEDTLS_CUSTOM_CERTIFICATE_BUNDLE`. **That root expires 2028-01-28.**
- SNTP (`pool.ntp.org`) provides wall-clock time used only to generate chronologically ordered history keys; record timestamps are always server time.
- Wi-Fi power save is off by default (`WIFI_POWER_SAVE 0`) for latency.
- The access point's channel is stored in NVS (`wifi/channel`) and used on the next connect to skip the all-channel scan; it is cleared when the AP is not found there (reason 201).
- Time to the dashboard is measured: `diag.bootOnlineMs` (boot → first successful upload) and `diag.linkOnlineMs` (Wi-Fi association → first upload), also logged as `Dashboard online: …`.

### Build configuration

ESP-IDF v6.0.1, target `esp32`, 4 MB flash, partition table `partitions_singleapp_large.csv` (1.5 MB app; build ≈ 1.0 MB). Both `sdkconfig` and `sdkconfig.esp32doit-devkit-v1` carry the same changes. Component dependencies are listed in `src/CMakeLists.txt`.

## Firebase data model

All device paths are under `devices/<DEVICE_ID>/` (`DEVICE_ID = "beacon-01"`, matching `device.id` in `website/js/config.js`).

### `live` — replaced every 2–60 s by situation (PUT, or multi-path PATCH at the device root together with a history point)

| Field | Type | Notes |
|---|---|---|
| `status` | string | Always `"Online"` when written; the website computes freshness itself |
| `timestamp` | number | Server time (ms) |
| `deviceName`, `fw`, `uptimeSec`, `heartbeatSec` | string/number | Identity and the current (adaptive) heartbeat interval |
| `source`, `moving` | string, bool | 1.4.0+: `gnss` (fix measured within 30 s) or `last_known`; `moving` = fresh fix with speed ≥ 3 km/h |
| `wifi` | object | 1.5.0+: `scan` (`bssid/rssi/channel;…`, 12 strongest, BSSID as 12 hex digits), `scanAgeSec`, `count`, `places` (`none`/`loaded`/`unavailable` = device-side database) |
| `location` | object | 1.6.0+: location engine result: `source` (`gnss`/`wifi`/`last_known`), `fresh`, `lat`, `lng`, `accuracyM` (grown with age when not fresh), `confidence`, `ageSec`, `speed`, `course`, `place`/`exact` (Wi-Fi) |
| `cell` | object | 1.6.0+: serving cell `mcc`, `mnc`, `lac`, `cid` (AT+CCED); not a position by itself |
| `wifiFix` | object | 1.5.0+, only when the device can read the places and matches: `place`, `lat`, `lng`, `accuracyM`, `confidence` (0–1), `exact` |
| `network`, `wifiRssi` | string, number | `"Wi-Fi"`, dBm |
| `gpsEnabled`, `gpsFix` | bool | `gpsFix` = fix ≤ 30 s old |
| `lat`, `lng`, `fixAgeSec` | number | Last known position; omitted before the first fix |
| `speed` | number \| null | km/h; null without a current fix |
| `course`, `satellites`, `hdop` | number | Present only when known (NMEA); `satellites` = used in the fix |
| `satsInView`, `fixType`, `accuracyM` | number, string, number | 1.3.1+: satellites in view (all constellations), `2D`/`3D`, estimated error (m) of the filtered position |
| `gnss` | object | 1.3.1+: `gpsUsed`/`gpsView`, `bdsUsed`/`bdsView` (and `glo`, `gal`, `other` when present), `tracked` (satellites with signal), `snrAvg` (mean C/N0 of the 4 strongest, dB-Hz), `snrMax` |
| `battery` | number \| null | 1.3.1+: % from a Li-ion curve of the filtered `AT+CBC?` voltage (`batteryMv`), or the modem's % when it reports no voltage. `charging` (CBC status 1), `noBattery` (status 2), `batteryLow` (≤ `BATTERY_LOW_PCT`, not charging) |
| `modemOk`, `simReady`, `simStatus`, `gsmRegistered`, `gsmCsq`, `signal` | mixed | `simStatus` is the A9G's answer (`READY`, `SIM PIN`, `NOT INSERTED`, …); `signal` is a label (`No SIM`, `SIM locked`, `Good`, …) |
| `sosActive` | bool | SOS sequence running on the device |
| `geofence` | object | `state` (`none` no enabled zones, `unknown`, `inside`, `outside`, `unavailable` zones unreadable); `zone` (current or nearest zone) and `distanceM` (outside only). Firmware 1.3+ |
| `diag` | object | `resetReason`, `bootCount`, `heapFree`, `heapMin`, `uploadsOk`, `uploadsFailed`, `wifiReconnects`, `timeSynced`; 1.3+: `bootOnlineMs`, `linkOnlineMs` |

### `history/<pushId>` — appended for new fixes (≥ 15 s apart, HDOP ≤ 5)

`lat`, `lng`, `timestamp` (server), optional `speed`, `hdop`, `battery`. Keys are Firebase push IDs (server-generated by POST, or device-generated from SNTP time); both sort chronologically. **No retention: grows indefinitely.**

The dashboard never downloads the whole history: the first 8 characters of a push ID encode the time in ms (`pushKeyForTime` in `liveDataService.js`, same alphabet as `make_push_id` in `cloud_sync.c`), so `orderByKey().startAt(key(now − 24 h))` gives the live 24 h trail and `startAt(key(midnight)).endAt(key(next midnight))` gives one day (guardian's local time). No index is needed. A day holds at most ~5,800 points (one per 15 s).

### `sos_alert` — one current alert

- Trigger (PUT): `active: true`, `eventId`, `deviceName`, `stage: "triggered"`, `locationSource` (`last_known`/`none`), optional `lat`/`lng`, `timestamp`.
- Update (PATCH, never changes `active`), sent at every step: `stage` (`in_progress`/`completed`), `locationSource` (`current`/`last_known`/`none`), `lat`/`lng`, `smsSent`, `callStarted`, `callState` (`dialing`, `ringing`, `answered`, `ended`, `no_answer`, `failed`, `unconfirmed`), `callAnswered`, `callGuardian` (1/2), `callDurationSec` (answered calls), `callEndReason` (network release cause from `AT+CEER`, 1.4.0+), `updatedAt`. Phone numbers are never uploaded.
- Acknowledge (website): `active: false`, `acknowledgedAt`.

### `geofences/<pushId>` — written by the dashboard, read by the device

`name` (≤ 24 chars), `type` (`circle` or `polygon`; missing = circle), `lat`, `lng` (circle centre, or polygon centroid for display), `enabled`, `createdAt`, `updatedAt`, and per shape:

- circle: `radiusM` (25–5000 from the UI; the device accepts 10–100000);
- polygon: `points` — a flat array `[lat1, lng1, lat2, lng2, …]` with 3–16 corners (`GEOFENCE_MAX_POINTS`), not self-intersecting (checked by the dashboard). Flat so the firmware parses it without a JSON library.

Changing the shape writes `null` to the other shape's field. Inside/outside for a polygon uses ray casting and the distance to the nearest edge (local flat projection), so the exit margin and confirmation rules are the same as for circles. Max `GEOFENCE_MAX_ZONES` (8) enabled zones; the response must fit 4 KB (`s_response`), stored in NVS as a blob (`geofence/zones_v2`).

### `settings` — shared guardian settings

`historyDays` (0 = keep forever; default 30): the dashboard deletes older history points when a guardian opens it.

### `acl/<deviceId>` (outside `devices/`) — access list for the secure rules

`device` (UID of the device's Firebase account), `guardians/<uid>: true`. Editable only in the Firebase console; see `USER_GUIDE.md` §4.

### `places/<pushId>` — indoor Wi-Fi reference points (dashboard writes, device reads when allowed)

`name` (≤ 23 chars), `lat`, `lng` (reference position: the device's GPS at recording time or a map point), `radiusM` (15), `samples` (scans averaged), `aps` (`bssid/mean/std/seen;…`, ≤ 15 access points heard in ≥ half the scans), `createdAt`. Several recordings may share a name (rooms of one place). Matching: WKNN, identical in `wifi_locator.c` and `js/services/wifiLocator.js`.

### `geofence_alert` — one current alert (device)

- Exit (PUT): `active: true`, `type: "exit"`, `eventId`, `deviceName`, `zone`, `distanceM`, `lat`, `lng`, `detectedAgoSec`, `timestamp` (server; upload time).
- Return (PATCH): `returned: true`, `returnedZone`, `returnedAgoSec`, `returnedAt`.
- Dismiss (website): `active: false`, `acknowledgedAt`.

### `geofence_events/<pushId>` — leave/return log (device, POST)

`type` (`exit`/`enter`), `zone`, `lat`, `lng`, `detectedAgoSec`, `timestamp`. No retention (exits are rare); the dashboard reads the last 5.

### `guardians/<uid>/location`

Written by the website after the guardian clicks "Show my location" and grants permission: `lat`, `lng`, `updatedAt`, `uid`.

## Website (`website/`)

| Module | Responsibility |
|---|---|
| `js/config.js` | Device ID, Firebase web config (public), freshness thresholds, map settings; `?demo` switches to simulation; optionally imports git-ignored `config.local.js` |
| `js/services/liveDataService.js` | Auth-gated Firebase listeners (`live` value, `history` child_added/removed for the last 24 h with a 1-minute prune, `sos_alert`, `geofences`, `geofence_alert` value, last 5 `geofence_events`), one-day history loads (`loadHistoryRange`), zone writes, server-time offset, exact Online → Delayed → Offline timers, REST fallback when the SDK fails to load |
| `js/services/locationEngine.js` | Best position (GPS / Wi-Fi place / last known) with hysteresis; same rules as `location_engine.c` |
| `js/services/wifiLocator.js` | Wi-Fi scan/fingerprint formats, survey aggregation, WKNN matching (same thresholds as firmware) |
| `js/modules/placesController.js` | "Indoor places (Wi-Fi)" panel: record (scan collection with progress), list, delete, live match status |
| `js/services/geometry.js` | Distances, circle/polygon zone test (same rules as `geofence.c`), polygon area and self-intersection check |
| `js/services/geocodeService.js` | Reverse geocoding (OpenStreetMap Nominatim): requests 1.1 s apart, memory + localStorage cache, reuse within 40 m |
| `js/demoData.js` | In-memory simulated device |
| `js/app.js` | Wiring: auth UI, status chip/notice, actions, theme, toasts |
| `js/modules/mapController.js` | Leaflet map, device/guardian markers, incremental trail (dots on a canvas renderer), zone shapes and the zone editor (circle: centre pin + edge resize handle; polygon: corner pins, mid-edge pins to insert, click to remove) |
| `js/modules/sidebarController.js` | Panel rendering (diffed DOM updates), location history list and day summary (points, time span, distance), diagnostics |
| `js/modules/sosController.js` | SOS banner with call progress and place name, tab title, chime |
| `developer.html` + `js/developer.js` | Developer "Device check" page (opened from Settings when Developer mode is on): plain-language verdict, six-step data path, SOS readiness and last-SOS timeline, quality/connection/power cards, technical details; disabled by `features.developerMode: false` |
| `js/modules/geofenceController.js` | Safe-zones panel (list, circle / custom-shape editor, on/off, delete), inside/outside status, amber exit banner, recent events; checks zones in the browser when the device reports no zone state |

**Freshness:** with heartbeat `h` seconds (from `heartbeatSec`, default 10 for older firmware): Delayed after `max(staleAfterMs, 1.8h)`, Offline after `max(offlineTimeoutMs, 3h)` — 9 s / 15 s for a 2–5 s heartbeat; with 1.4.0's adaptive interval 27 s / 45 s while still, up to 108 s / 180 s with a low battery. Re-evaluated at the exact threshold, on tab focus/visibility, and when the browser comes back online.

## Security model (current)

| Area | Current state | Risk |
|---|---|---|
| Device → Firebase writes | Unauthenticated; rules allow `.write: true` on `devices/beacon-01` | Anyone with the database URL can forge location/SOS |
| Guardian reads | Rules require `auth != null` | Any authenticated user can read, including self-registered accounts if sign-up is enabled |
| Guardian location | Rules restrict `guardians/<uid>` to that uid | OK |
| Safe zones | `devices/beacon-01/geofences` readable without auth so the device can download them | Zone centres (e.g. home) are public to anyone with the database URL; fixed by device auth (S2) |
| Place names | Browser sends device coordinates to `nominatim.openstreetmap.org` | Third-party sees locations; disable or self-host if unacceptable |
| Firebase web config | In `website/js/config.js` (public by design) | Restrict the API key to the hosting domain for production |
| Device secrets | `pins_config.local.h` compiled into flash; no flash encryption | Readable from a stolen board |
| TLS | Certificate-validated HTTPS | OK; root expiry 2028 |

The development rules are in `USER_GUIDE.md` §4. Planned hardening is in `docs/TASKS.md`.
