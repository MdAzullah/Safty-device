# Implementation plan — Intelligent hybrid location tracking

Goal: smartphone-like live location (GNSS outdoors, Wi-Fi indoors, cell fallback) on the existing ESP32 + A9G, without new hardware, keeping SOS first. Verified capabilities and limits: [`CAPABILITY_REPORT.md`](CAPABILITY_REPORT.md). Progress: [`PROJECT_STATUS.md`](PROJECT_STATUS.md). Measurements: [`TEST_REPORT.md`](TEST_REPORT.md).

Rules: one phase at a time; build, flash, test, then SOS regression after each phase; no paid services or new dependencies without approval; nothing marked verified without a device/browser observation.

## Phase 0 — Analysis and capability report ✅
Read-only A9G probe; findings and limits documented.

## Phase 1 — Live GNSS and modem manager (no new services) ✅ implemented, partly verified
- Central A9G receive router (`a9g_module.c`): one task owns UART RX; NMEA → GNSS parser, everything else → AT reply stream buffer. Fixes reply corruption by NMEA.
- Continuous 1 Hz GNSS (`AT+GPSRD=1`), epochs published per second; stream supervision and `AT+LOCATION` fallback.
- Quality gates (quality 1/2/4/5, ≥ 4 satellites, HDOP ≤ 8), jump rejection, adaptive Kalman-style filter (from 1.3.1).
- Adaptive uploads: 2 s moving / SOS, 15 s still, 30 s in a safe zone, 60 s low battery; immediate upload after 15 m movement. History by distance (10 m) or every 5 min.
- Dashboard: smooth marker glide, accuracy circle, source chip (GPS · Outdoor · Live / Last known · No sky view), measured vs last-known styling.
- Pending: SOS regression on 1.4.0 (needs a physical button press), walking/vehicle latency test.

## Phase 2 — Local Wi-Fi fingerprinting (no new services) ✅ implemented (1.5.0), field test pending
Implemented as planned with one change: surveys are collected by the dashboard from the device's periodic scans (the device cannot read commands until device authentication exists), and matching runs on the dashboard as well as on the device (when it may read `places`).

- `wifi_scan.c`: scan (BSSID, RSSI, channel) only when GNSS has no good fix, at most every 30-60 s, never during SOS; passive per-channel time kept short to limit Wi-Fi interruption.
- Reference database built from **authorized surveys**: on the dashboard the guardian presses "Record this place" while the device is there; the device scans N times and stores the averaged fingerprint with the reference position (GNSS fix or a map point the guardian sets). Stored in Firebase `devices/<id>/places/<id>` and cached in device NVS (offline recognition).
- Estimation: WKNN over RSSI vectors (missing AP → floor value, e.g. −100 dBm; k = 3; weights 1/distance), confidence from AP overlap ratio and match distance; below threshold → no estimate. "At <place>" shown only above a validated confidence; otherwise "Near <place>" with an accuracy radius.
- Output: `live.location = {source: "wifi_fp", lat, lng, accuracyM, confidence, place}`.
- Tests: mapped room vs neighbouring room vs unmapped place; AP switched off; RSSI noise.

## Phase 3 — Hybrid location engine (no new services) ✅ implemented (1.6.0)
- `location_engine.c`: candidates from GNSS, Wi-Fi fingerprint, (later) online Wi-Fi, cell, last known; each with accuracy, confidence, age. Select by smallest effective error (accuracy grown with age and speed), with hysteresis (a new source must be clearly better for a few seconds) and movement consistency checks to avoid jumps.
- Every record: lat, lng, source, accuracyM, confidence, measuredAt (server time − age), valid, speed/heading when known. Never present stale or predicted coordinates as fresh.
- SOS SMS: best available location + source + accuracy + age.
- Dashboard: source-specific icons; indoor/outdoor indicator from the selected source.

## Phase 4 — Mobile internet (needs approval: data plan + `esp_modem`)
- Verify on the device first: `AT+CGDCONT` with Airtel APN, `ATD*99#` PPP, CMUX (so NMEA/AT continue during data).
- If PPP works: ESP32 lwIP over PPP; the same HTTPS client and certificate bundle; Wi-Fi preferred, automatic switch both ways; persistent connection; bounded offline queue (latest live never overwritten by queued history).
- SOS: data suspended during SMS/calls; SOS records queued first.
- If PPP/CMUX does not work: report the limitation; SMS remains the off-Wi-Fi channel.
- Then: AGPS (`AT+AGPS=1`) only after verifying faster TTFF; cell info (`AT+CCED`) collection.

## Phase 5 — Online positioning (needs approval: Google Geolocation API + Blaze for Cloud Functions, or another backend)
- Device uploads Wi-Fi/cell observations; a Cloud Function calls the API with the key stored server-side; throttling (per device per minute/day), caching by AP set, IP fallback disabled (`considerIp: false`).
- Results enter the hybrid engine as `wifi_online` / `cell` candidates.

## Phase 6 — Security and privacy ✅ implemented (1.6.0), owner setup pending
Device sign-in (Firebase Auth email/password, refresh token in NVS), `acl` rules, history retention controls on the dashboard. Fingerprint BSSIDs are stored as recorded (hashing would prevent device-side matching without a key); access is limited by the rules.
- Device authentication (dedicated Firebase account, refresh token in NVS, `?auth=`), rules restricting writes to that UID and reads to listed guardians; remove the public geofence read.
- Retention: history auto-trim (e.g. 30 days) and guardian delete controls; minimal fingerprint data (BSSID hashes where possible).

## Phase 7 — Battery and data optimization ◐ partly (adaptive uploads + scan cadence in 1.4–1.6; measurement pending)
- Measure current per mode (needs a USB power meter, not a device change); then tune GNSS low power (`AT+GPSLP`), scan cadence, upload intervals; low-battery energy mode.

## Phase 8 — Validation campaign
Outdoor open area, mapped/unmapped indoor, walking/vehicle, weak signals, Wi-Fi↔GPRS, internet loss, SOS during tracking, low battery, restart, 24 h soak. Metrics: accuracy vs reference points, latency, TTFF, battery, API usage, SOS reliability.

## Decisions needed from the owner
1. Airtel data pack for Phase 4 (yes/no).
2. Approval to add `esp_modem` (Espressif managed component).
3. Google Geolocation API + Firebase Blaze plan (paid beyond free usage) for Phase 5, or skip online positioning.
