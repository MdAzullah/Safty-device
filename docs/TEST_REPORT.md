# Test report

Only results actually observed are listed as passed. Device: firmware version as noted, Airtel SIM, GNSS antenna as noted. Locations are not recorded here (privacy).

## Firmware 1.6.2 — Wi-Fi positioning fixes (2026-11-27)

| Test | Method | Result |
|---|---|---|
| Health check before the fix (1.6.0) | 90 s log, JS checks, demo pages | ✅ 30 min uptime, 91 fixes/90 s (±1–2 m, 0.0 km/h still), all uploads OK; JS syntax, geometry and Wi-Fi tests pass; both pages load without script errors; place-name API (Nominatim) answers |
| Wi-Fi scan cadence | Serial log | ✅ every 15 s without GPS (20 s with), 6–11 APs per scan, upload after each scan indoors |
| Matching with realistic dropouts | Node simulation, 400 trials each | Before: At Home 62 % / Near 34 % / none 5 %. After weighting: 92 / 3 / 5. After merging two scans: **100 / 0 / 0**. Unknown place: none 100 %. Next door (APs −15 dB): none 100 %. Other recorded place: always identified as itself |
| Online geolocation API (Google) | — | Not connected (Phase 5 needs approval) |
| Real indoor recognition | Owner | ⏳ Pending: record a place, then check "Wi-Fi: at …" |
| Dashboard with device-shaped records | Headless Edge, real (non-demo) code path | ✅ Records without GPS / with modem down, and with GPS + location + GNSS + cell, processed without errors; badge "Online" |
| A9G recovery after it lost power | Serial log | ✅ Modem answered again without a device restart; after a clean boot: A9G 4.3 s, SIM ready (CSQ 21), online 5.3 s, scans 13–15 APs every 15 s, no modem-event flood |

## Firmware 1.6.0 — speed fix, Phases 3/6/7 (2026-11-26)

| Test | Method | Result |
|---|---|---|
| Build | `idf.py build` | ✅ No warnings (31 % free) |
| Speed while still | Serial log, 76 fixes, device stationary | ✅ 0.0 km/h on all 76 (before: receiver noise shown) |
| Speed while walking / driving | — | ⏳ Pending (owner) |
| Cell info | Serial log | ✅ `+CCED:404,100,20a,5bf0,…` parsed (MCC 404; MNC shown as 100, expected 10 — unverified padding) |
| Uploads with `location`/`cell` fields | Serial log | ✅ 15 s cadence, no payload overflow |
| Location engine (dashboard) | Headless Edge `?demo` | ✅ GPS → Wi-Fi place indoors → last known when both gone |
| Retention settings | Headless Edge `?demo` | ✅ Controls present; deletion not exercised on the real database |
| Device sign-in | — | ⏳ Pending owner setup (account + credentials); unauthenticated fallback verified (normal uploads) |

### Validation checklist still open (Phase 8)
Outdoor open area accuracy vs a known point · mapped room / neighbouring room / unmapped building (Wi-Fi) · walking and vehicle (speed, 2 s updates, glide) · weak GPS and weak cellular · Wi-Fi loss and return · complete internet loss · SOS during movement · low battery beeps · unexpected restart during SOS · 24 h soak · current per mode.

## Firmware 1.5.0 — Phase 2 (2026-11-26)

| Test | Method | Result |
|---|---|---|
| Build | `idf.py build` | ✅ No warnings (31 % free) |
| Wi-Fi scan on the device | Serial log | ✅ 11 access points in 1.9 s; uploads continue (15 s still) |
| Places download by the device | Serial log | ⚠️ `GET places -> 401` (rules); dashboard matching used instead, as designed |
| WKNN matcher | Node unit check | ✅ clean scan of a recorded place → exact (confidence 1.0); degraded scan (2 APs missing, −12 dB) → rejected, never exact; unknown place → rejected; two places distinguished |
| Indoor display | Headless Edge `?demo` | ✅ no fresh GPS → chip "Wi-Fi · At Home · Indoor", place line "At Home · Wi-Fi, ±15 m", dashed marker at the place |
| Recording a place | Headless Edge `?demo` | ✅ progress from scans, save, list; developer page shows match and scores |
| Real indoor recognition | Owner, signed-in dashboard | ⏳ Pending |
| Mapped vs neighbouring room, AP switched off | — | ⏳ Pending (thresholds are initial values; tune with field data) |

## Firmware 1.4.0 — Phase 1 (2026-11-26)

| Test | Method | Result |
|---|---|---|
| Build | `idf.py build` | ✅ No warnings; app 1.04 MB (32 % free) |
| Continuous GNSS stream | Serial log, 65 s, antenna outdoors | ✅ 66 fixes in ~65 s (1 Hz); stream started 4.8 s after boot |
| AT replies with NMEA streaming | Serial log | ✅ SIM `READY`, CSQ 25, battery read correctly while NMEA streams (router separates them) |
| Adaptive upload interval (still) | Serial log | ✅ `PUT live` every ~15 s while stationary (was 5 s) |
| Adaptive upload (moving, 2 s) | Walk/vehicle test | ⏳ Not yet tested |
| Capability probe after the router change | Serial log | ⚠️ Ran on the first boot after flashing (not captured); skipped after the next reset as designed |
| Dashboard: accuracy circle, source chip, glide | Headless Edge, `?demo` | ✅ "GPS · Outdoor · Moving"; stale → "Last known · 3 min old · No sky view (indoors?)"; no script errors |
| SOS regression on 1.4.0 | Physical button + serial log (2026-11-26) | ⚠️ **Owner: the call did not reach the phone.** Device side: alert queued at once; recent fix used (no GPS wait); one-segment SMS (127 chars) sent **4.9 s** after the press; call dialed at **5.0 s**; `AT+CLCC` reported **ringing at 9.3 s**; not answered → hung up after 45 s, "nobody answered" pattern; sequence complete in 51.3 s (one guardian). Owner to confirm SMS and ringing on the phone |
| SOS with a new guardian number | Button + serial log + owner's phone (2026-11-26) | ✅ SMS received; call rang and was answered; `AT+CLCC` showed the call active (`+CLCC: 1,0,0,…`); afterwards uploads back to 15 s (sequence finished). Conclusion for the first test: the device side worked; the old number's phone/line did not take the call |
| SMS prompt with NMEA streaming | Same SOS log | ⚠️ NMEA on the same line as the `> ` prompt reached the SMS reply (SMS still sent). Fixed: the prompt ends the line in the router; boot after the fix verified, SMS path to re-check at the next SOS test |
| Developer "Device check" page | Headless Edge, `?demo`, desktop and 390 px | ✅ Verdict, 6-step flow with explanations, SOS checklist + timeline, quality/connection/power cards, technical details; reached from Settings → Developer mode (`</>` icon); no horizontal scroll at 390 px |
| 24 h soak | — | ⏳ Pending |

## Firmware 1.3.1 (2026-11-26)

| Test | Result |
|---|---|
| GNSS mode | ✅ `AT+GPSMD?` → 2 (GPS + BeiDou) |
| Indoors | ❌ 0 satellites in view, no signal on any (expected: GNSS cannot penetrate the roof) |
| Outdoors, TTFF after ESP32 reset | ✅ 8 s (GNSS stays powered: warm/hot start); 23 s on an earlier run |
| Outdoors, signal | ✅ 6 satellites (4 GPS + 2 BeiDou), 29–34 dB-Hz |
| Accuracy estimate | ✅ ±8 m → ±3–4 m after a few fixes |
| Stationary wander, 1 min, 13 fixes | ✅ raw: mean 3.0 m / max 9.2 m; filtered: mean 1.8 m / max 4.9 m |
| SIM status with NMEA | ✅ after the fix: READY for 2 min (before: false "UNRECOGNIZED") |
| Battery | ⚠️ CBC gives 85 %, status "external power", **no voltage** → modem estimate used |

## Earlier verified (firmware 1.2–1.3.0)
See `docs/TASKS.md` "Done": SOS button, SMS and call (1.2), Wi-Fi uploads, online after boot 5.1–5.5 s, polygon zones build.

## Not yet tested (all phases)
Mapped/unmapped indoor positioning (Phase 2), Wi-Fi↔GPRS (Phase 4), complete internet loss with buffering, low battery behaviour, unexpected restart during SOS, vehicle movement, API usage (Phase 5), battery consumption per mode.
