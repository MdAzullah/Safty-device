# Changelog

Format: newest first. Firmware versions follow `FIRMWARE_VERSION` in `firmware/include/pins_config.h`. Verification status per item is tracked in `docs/TASKS.md`.

## Unreleased

### Firmware 1.6.1–1.6.2 + website — 2026-11-27 (Wi-Fi positioning fixes; flashed)
- **Matching robustness:** access points weighted by strength (weight = (mean + 95) / 35, 0.15–1), so weak APs that drop in and out between scans barely change the score; the last two scans (≤ 45 s apart) are merged before matching (firmware and dashboard). Simulated with realistic dropouts (6–11 of 11 APs heard): correct "At Home" rose from 62 % to 92 % (single scan) and 100 % (two merged); unknown places and the neighbour's flat (same APs 15 dB weaker) stay unrecognised; another recorded place is never confused with Home.
- Wi-Fi scans every 20 s with a GPS fix (was 60 s when still), 15 s without; scan results valid for 150 s (was 90 s, which made the match flicker with 30–60 s uploads). Recording a place takes about a minute again.
- **Weak-signal GPS trusted less:** the location engine multiplies GNSS error ×1.5 / ×3 / ×5 below 35 / 30 / 25 dB-Hz mean signal (reflections indoors and near buildings), so a confident Wi-Fi match can win near windows.
- Dashboard: a "Wi-Fi: at Home (92 % sure)" line in the Location section, shown even while GPS is used.
- Every Wi-Fi scan is logged (count and duration).
- Repeated modem status codes (the A9G sends a burst of `+CIEV` at power-up) are logged only when they change or every 10 s.
- Website: a start-up check on both pages shows "The page did not start. Press Ctrl+Shift+R…" after 8 s if the scripts failed to load (for example a stale cached file after an update), instead of staying on "Connecting".

### Firmware 1.6.0 — 2026-11-26 (Phases 3, 6, 7 and speed fix; flashed)
- **Speed fix:** GNSS reports 0.2–3 km/h of noise when still; speed is now 0 below 2 km/h or when the filtered position stays within 6 m for 10 s, with light smoothing. The old 8 m-per-fix jitter rule (written for 5 s fixes) made position-derived speed 0 for any walking speed at 1 Hz. Verified: 76/76 stationary fixes report 0.0 km/h.
- **Location engine** (`location_engine.c`): best of GNSS / Wi-Fi place / last known by effective error (accuracy grown at 1.4 m/s with age), with switching hysteresis; published as `live.location` (`source`, `fresh`, `lat`, `lng`, `accuracyM`, `confidence`, `ageSec`, speed/course, place).
- SOS SMS states the GPS accuracy ("Live location (GPS +-4m)").
- **Device sign-in** (Firebase Authentication email/password, refresh token in NVS, ID token renewed 5 min before expiry, `?auth=` on every request; unauthenticated fallback while not configured). Enables guardian-only rules and device reads of safe zones and places (`USER_GUIDE.md` §4).
- **Serving-cell info** (`AT+CCED=0,1` every 60 s) as `live.cell` (MCC, MNC, LAC, CID) for future network positioning; reply format logged once (this A9G: `+CCED:404,100,20a,5bf0,…`; MNC printed as 3 digits, unverified).
- **Power/data:** Wi-Fi scans every 60 s when still with a fix, 120 s with a low battery (15 s without a fix, 30 s moving).

### Firmware 1.5.0 — 2026-11-26 (Phase 2: indoor Wi-Fi positioning; flashed)
- **Wi-Fi scanning** in the cloud task (`wifi_scan_now`): active scan of nearby access points every 15 s without a fresh GNSS fix, every 30 s with one, never during SOS (~1.9 s per scan measured, 11 APs). The strongest 12 are uploaded as `live.wifi.scan` (`bssid/rssi/channel;…`); without a fresh fix the scan is uploaded at once.
- **`wifi_locator.c`**: WKNN fingerprint matching (k = 3, missing AP = −100 dBm, confidence from RSSI distance × AP overlap × place share; "exact" ≥ 0.70 with ≥ 3 common APs, "near" ≥ 0.40, otherwise rejected). Places downloaded from `devices/<id>/places` when readable and kept in NVS (offline recognition); the device's match goes to `live.wifiFix`.
- SOS SMS with only a last-known GNSS position adds "Now at/near <place> (Wi-Fi)" when a Wi-Fi match exists.
- `s_response` 8 KB, heartbeat body 2.5 KB.

### Firmware 1.4.0 — 2026-11-26 (Phase 1 of the hybrid location plan; flashed)
- **Central A9G receive router** (`a9g_rx` task): NMEA vs AT replies separated at the UART, fixing NMEA (including `+GPSRD:$…` lines) leaking into replies.
- **Continuous 1 Hz GNSS** (`AT+GPSRD=1` kept on), one epoch per second; stream supervision and `AT+LOCATION` fallback; epochs consumed during SOS too.
- **Adaptive uploads:** 2 s moving/SOS, 15 s still, 30 s in a safe zone, 60 s low battery; immediate upload after 15 m; `heartbeatSec` reports the current interval.
- **History by distance:** a point after 10 m of movement (≥ 5 s apart) or every 5 min while still.
- `live.source` (`gnss` / `last_known`) and `live.moving`.
- Safe-zone exit confirmation raised to 5 fixes (5 s at 1 Hz).
- Read-only A9G capability probe once per firmware version (`docs/CAPABILITY_REPORT.md`).
- The SMS prompt `> ` ends a line in the receive router (NMEA following it on the same line had reached the SMS reply).
- **Call diagnostics:** call-related unsolicited codes (`NO CARRIER`, `BUSY`, `+CIEV`, `RING`, …) are captured by the router and logged (numbers masked); each change of the `AT+CLCC` answer is logged; after every SOS call the release cause is read with `AT+CEER` and sent as `sos_alert.callEndReason`.

### Website — Phases 3 and 6
- `js/services/locationEngine.js`: the same engine in the browser (it can use the dashboard's Wi-Fi match); marker, Location chip, place line and notice follow its choice.
- Speed shows "0 km/h · not moving" when the device is still.
- Settings: **Keep location history** (shared `devices/<id>/settings/historyDays`, automatic deletion of older points, batched) and **Delete all location history**.
- Developer page: "Position shown to guardians" (engine choice) and the mobile cell.

### Website — Phase 2
- **Indoor places (Wi-Fi)** panel: record a place while the device is there (name; position from the device's fresh GPS or a pin on the map); the next 3–4 Wi-Fi scans are averaged into a fingerprint (`devices/<id>/places/<push>`: `name, lat, lng, radiusM, samples, aps: "bssid/mean/std/seen;…"`); list and delete recordings; live status ("Now: at Home · 92 % sure, 5 networks match").
- `js/services/wifiLocator.js`: the same WKNN algorithm and thresholds as the firmware; the dashboard matches when the device cannot read the places.
- Indoors (no fresh GPS) a Wi-Fi match moves the marker to the estimate (dashed ring, accuracy circle), sets the chip "Wi-Fi · At/Near <place> · Indoor", the place line and the notice. Recorded places are shown on the map.
- Developer page: "Indoor (Wi-Fi)" fact, last scan list and match scores per recorded place.

### Website — Phase 1
- **Settings** (gear icon): browser alerts (moved from Actions) and **Developer mode** (saved per browser), which adds a `</>` link to a separate **Device check** page (`developer.html`, `js/developer.js`): an overall verdict with what to do, the six steps from satellites to the screen (tap for a plain explanation), SOS readiness checklist and last-SOS timeline with the network's call-release reason in everyday words, location quality, connection and power cards, and technical details (timing, all values, raw records) folded away. `features.developerMode: false` in `js/config.js` removes both for production.
- Device marker glides between updates; accuracy circle from `accuracyM` (hidden for last-known positions); Location chip "GPS · Outdoor · Live/Moving" or "Last known · age · No sky view (indoors?)".

### Firmware 1.3.1 — 2026-11-26 (flashed; GPS verified outdoors, battery voltage not reported by this A9G)
- **GPS accuracy:** every good GGA epoch in the NMEA window is averaged, weighted by 1/HDOP²; epochs with dead-reckoning/simulated quality, fewer than `GPS_MIN_SATELLITES` (4) satellites or HDOP above `GPS_MAX_HDOP_ACCEPT` (8) are discarded (RMC alone no longer vouches for them). A position filter (Kalman-style, error grows with the receiver's speed) averages out wander while still and follows promptly when moving; one far-off fix is held back, a second confirms a real move.
- New `/live` fields: `satsInView` (GSV, all constellations), `fixType` (`2D`/`3D`, GSA), `accuracyM` (estimated error of the filtered position). The first NMEA read logs which sentence types the A9G sends.
- **Battery:** percentage from a Li-ion curve of the median-filtered, smoothed `AT+CBC` voltage (polled every 20 s); no upward flicker while on battery; `charging` / `noBattery` from the CBC status field; `batteryLow` at ≤ 20 %; the modem's own estimate moves to `diag.batteryModemPct`.
- **GNSS:** at bring-up the firmware queries `AT+GPSMD?` (this A9G answers mode 2 = GPS + BeiDou) and selects GPS + BeiDou if a module reports GPS only. Per-system satellites used/in view (GSA/GSV, incl. `$GNGSA` system IDs) and signal strength (C/N0 of the 4 strongest, dB-Hz) are reported as `live.gnss`; the NMEA window is 3.2 s (3 epochs averaged).
- AT replies skip lines starting with `$`: NMEA still arriving after `AT+GPSRD=0` had pushed `+CPIN` out of the reply buffer and caused false "SIM not ready (UNRECOGNIZED)".
- The "GPS no fix" diagnostics also log one raw GGA and GSV sentence.
- A "GPS no fix" log line (every 30 s) gives the GGA quality, satellites used / in view, HDOP and rejected epochs.
- **Low-battery reminder:** "beep-beep-beeeep" (falling) at ≤ 20 % while not charging, every 5 min; every 2 min at ≤ 10 %.

### Firmware 1.3.0 — 2026-11-26 (flashed; boot and dashboard connection verified, SOS/GSM features not yet tested)
- **Faster SOS:** uses the modem task's fix if under 15 s old instead of always waiting up to 10 s for a new one (otherwise waits at most 4 s); one-segment SMS (≤ 160 characters, also sent without a location); SMS to the first guardian, call, then SMS to the second guardian (`SOS_CALL_FIRST` option).
- **Call tracking:** `AT+CLCC` every second (ringing / answered / ended); unanswered calls are hung up after 45 s and the second guardian is called; answered calls ended after 10 min; fallback to the old 25 s hold if the modem does not report call status. `sos_alert` gets `callState`, `callAnswered`, `callGuardian`, `callDurationSec` and `stage: "in_progress"` updates.
- **Buzzer on GPIO 23** (was 5) with a non-blocking pattern task: boot, online, Wi-Fi lost, first GPS fix, modem error, safe-zone exit (optional), and SOS sounds that repeat until the guardian answers, go silent while the call is connected, and differ for "call ended" and "nobody answered". Active buzzer by default, `BUZZER_PASSIVE` for PWM tones, `SOS_SILENT` for a discreet SOS.
- **Safe zones (geofence):** zones downloaded from `geofences` (kept in NVS), checked on every fix in the modem task (works without Wi-Fi), exit/return SMS to the first guardian, `geofence_alert` / `geofence_events` uploads, `live.geofence` state.
- **Faster online:** Wi-Fi reconnect back-off capped at 5 s (was 30 s); AP channel cached in NVS to skip scanning; `diag.bootOnlineMs` / `diag.linkOnlineMs` and a `Dashboard online` log line measure the delay.
- A background SMS is cancelled (ESC) as soon as SOS needs the modem.
- A 401/403 that `esp_http_client` reports as `ESP_ERR_NOT_SUPPORTED` is treated as the HTTP status (no retry, connection kept), so a denied `GET geofences` marks the zones unavailable.
- The A9G's `+CPIN:NO SIM` answer is labelled "No SIM" (was "SIM error").
- Polygon safe zones (`type: "polygon"`, flat `points`, up to 16 corners): ray-casting inside test and distance to the nearest edge; zone download buffer 4 KB; zones kept in NVS as a blob (`zones_v2`).

### Website — 2026-11-26
- Location panel: Satellites ("9 used / 17 in view", amber below 4), fix type (2D/3D), accuracy from the device's filtered error (`accuracyM`; HDOP × 5 m for older firmware).
- GNSS line under the location metrics: "GPS 6/10 · BeiDou 3/7 · signal 36 dB-Hz (strong)", a hint to move the antenna when the signal is weak, and "No satellites received. Check the antenna…" when nothing is received.
- Battery row: "% · V · Charging / Low / No battery"; red at ≤ 20 %; a toast and browser alert once when the battery becomes low.
- Place names (OpenStreetMap Nominatim) under the coordinates, in the device tooltip, SOS banner, exit banner, and on click in Recent locations.
- Safe zones panel: add/edit with a draggable map pin and radius slider, on/off switch, delete, inside/outside status, recent events; zones drawn on the map; amber exit banner with Dismiss; checks zones in the browser when the device does not report a zone state.
- SOS banner shows call progress (calling, ringing, answered, call duration, no answer).
- Optional browser notifications for SOS, safe-zone exit and device back online (while the tab is open in the background); "Device is back online" toast.
- Diagnostics show online-after-boot and Wi-Fi-link-to-online times. Demo mode simulates the SOS call sequence and has a sample zone.
- `tools/check-device.mjs` prints the safe-zone state, online timing and last SOS call result.
- Safe zones can be a **circle** (drag the centre pin; resize with the edge handle or the slider, 25 m–5 km) or a **custom shape** (click the map to add corners, drag corners in any direction, drag a mid-edge dot to add a corner, click a corner to remove it; undo/clear; 3–16 corners; crossing edges are rejected). Switching shape keeps roughly the same area. The zone list shows radius, or corners and area.
- The map trail shows only the **last 24 hours** (only that window is downloaded; points older than 24 h drop off every minute).
- **Location history by day:** "Last 24 h", "Today", "Yesterday" and a date picker load that day's points (local midnight to midnight) onto the map with a summary (points, time span, distance); "Back to live" returns. Clicking a row highlights the point on the map and shows its place. Today's view keeps adding live points.

## Earlier unreleased work (uncommitted since `5da2126`)

### Firmware 1.2.0 — 2026-10-28
- SOS requires a continuous 1 s press (`SOS_LONG_PRESS_MS`); noise and taps are ignored.
- SOS pre-empts background A9G commands; the SOS completion update is sent immediately after the alert.
- Heartbeat every 5 s (`heartbeatSec` reported); combined live + history multi-path PATCH once SNTP time is synced.
- One immediate retry on HTTPS transport errors; Wi-Fi reconnect back-off (1–30 s), DHCP stall recovery, lost-IP handling; Wi-Fi power save off by default.
- GPS via NMEA (`AT+GPSRD`) with real speed, course, satellites, HDOP; automatic fallback to `AT+LOCATION`; rejects implausible jumps; low-accuracy fixes excluded from history.
- Task watchdog (60 s) on cloud and modem tasks; restart after 10 min without a successful upload.
- `diag` object in `/live` (reset reason, boot count, heap, upload counters, Wi-Fi reconnects, clock sync); boot count in NVS.
- SIM detection accepts `+CPIN:READY` and `+CPIN: READY`; `simStatus` reports the modem's SIM answer; `signal` distinguishes "No SIM", "SIM locked", "SIM error".
- Flash size set to 4 MB.

### Firmware 1.1.0 — 2026-10-28
- Split into `safety_task`, `cloud_task`, `modem_task`; new `cloud_sync.c` and `device_state.c`.
- Heartbeat to `/live` independent of GPS fix, SIM, and modem; unknown values reported as null.
- SOS alert published immediately on press and updated with location and SMS/call results.
- A9G recovery when it stops responding; one-shot SIM/registration/SMS setup.
- Removed unused A9G GPRS/HTTP code; no fake battery/signal defaults.
- Large single-app partition (1.5 MB); added GlobalSign Root CA to the TLS bundle (fixes `No matching trusted root certificate`).

### Website — 2026-10-28
- Fixed truncated Firebase API key (sign-in previously impossible).
- Listeners attached after sign-in and re-attached on every sign-in; permission errors shown in the UI.
- Freshness from Firebase server time with Online / Delayed / Offline at exact thresholds; re-checks on tab focus/visibility/online.
- History via `child_added`/`child_removed`; diffed DOM updates; deferred script loading; `?demo` mode.
- Redesign: design tokens for light/dark, IBM Plex type, SVG icons, sign-in card, status chip, panel sections (location, health, actions, history, diagnostics), SOS banner with chime, responsive phone layout, reduced-motion support.
- OpenStreetMap tiles with CSS colour grading (CARTO tiles require an API key).

### Tools and docs — 2026-10-28
- `tools/check-device.mjs` device status checker.
- `AGENTS.md`, `CLAUDE.md`, `docs/` (context, architecture, tasks, changelog); README rewritten; USER_GUIDE and website README updated.

## `5da2126` — Publish privacy-sanitized project snapshot
Initial committed version: ESP32/A9G firmware (GPS, SOS SMS/call, Wi-Fi uploads only with a GPS fix) and Leaflet dashboard with Firebase and demo modes.
