# Project status

Last updated: 2026-11-27 · Firmware on the device: **1.6.2** · Plan: [`IMPLEMENTATION_PLAN.md`](IMPLEMENTATION_PLAN.md) · Detailed issues/backlog: [`TASKS.md`](TASKS.md)

| Phase | State | Verified on device | Pending |
|---|---|---|---|
| 0 Analysis + capability report | ✅ Done | A9G probe results ([`CAPABILITY_REPORT.md`](CAPABILITY_REPORT.md)) | PPP/CMUX need a data plan to test |
| 1 Live GNSS + modem manager | ✅ Implemented | 1 Hz stream, clean AT replies with NMEA, 15 s uploads when still, **SOS regression passed** (SMS 4.9 s, call 5.0 s, ringing detected) | Moving test (2 s uploads, glide); answered-call path |
| 1b Settings + Developer "Device check" page | ✅ Implemented | Headless browser (desktop, 390 px) | Remove for production: `features.developerMode = false` in `website/js/config.js` |
| — SOS call not reaching the phone | ✅ Resolved | With a new guardian number the SMS and call were received and answered | Old number's phone/line was blocking or diverting the call (device side worked) |
| 2 Local Wi-Fi fingerprinting | ✅ Implemented (1.5.0) | Device scans Wi-Fi (11 APs in 1.9 s) and uploads; dashboard matcher unit-checked; UI checked in `?demo` | Owner: record a place and check "At …" indoors; device-side matching needs `places` read permission (Phase 6) |
| — Speed shown while still | ✅ Fixed (1.6.0) | 76/76 stationary fixes report 0.0 km/h | Check while walking |
| 3 Hybrid location engine | ✅ Implemented (1.6.0) | Firmware publishes `live.location`; dashboard engine checked in `?demo` | Field check of indoor↔outdoor transitions |
| 4 Mobile internet (GPRS/PPP) | ⛔ Blocked | — | Needs an active **data pack** on the SIM and approval to add `esp_modem`; PPP cannot be verified without data |
| 5 Online Wi-Fi / cell positioning | ⛔ Blocked (data collection done) | Cell info collected (`live.cell`) | Needs approval for a paid geolocation API (Google) and a server for the key (Firebase Blaze); needs Phase 4 for use away from Wi-Fi |
| 6 Security and privacy | ✅ Implemented (1.6.0) | Builds; unauthenticated fallback works | **Owner setup**: device account, `acl`, credentials, secure rules (`USER_GUIDE.md` §4); then verify `Device signed in` |
| 7 Battery/data optimization | ◐ Partly | Adaptive uploads and Wi-Fi scan cadence | Current measurements need a USB power meter |
| 8 Validation campaign | ⏳ Needs the owner | — | See `TEST_REPORT.md` checklist |

## Phase 1 summary

**What:** central A9G receive router (NMEA vs AT replies); continuous 1 Hz GNSS; adaptive upload intervals and immediate upload on movement; distance-based history; `source`/`moving` fields; dashboard glide, accuracy circle and source chip.

**Why:** polling windows added up to ~10 s of delay and leaked NMEA into AT replies (false "SIM not ready"); fixed 5 s uploads wasted data when still and lagged when moving.

**Files:** `firmware/src/a9g_module.c`, `firmware/include/a9g_module.h`, `firmware/src/main.c`, `firmware/src/cloud_sync.c`, `firmware/include/pins_config.h`; `website/js/modules/mapController.js`, `sidebarController.js`, `js/app.js`, `js/services/liveDataService.js`, `js/demoData.js`, `index.html`, `css/style.css`.

**How to test:** flash; serial log shows `GNSS stream (1 Hz NMEA) started` and `STATE: GPS fix #n` once per second outdoors; `PUT live` every 15 s still / 2 s while walking; dashboard chip "GPS · Outdoor · Live/Moving"; hold SOS 1 s and check SMS, call, banner (regression).

**Known limits:** heartbeat 15–60 s when still means the dashboard marks the device Offline after ~45 s (still) to ~3 min (low battery) instead of 15 s; indoor/outdoor is inferred from satellite reception.
