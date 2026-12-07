/* =========================================================
   LOCATION ENGINE (dashboard) — one best position from all sources
   Same rules as the firmware (location_engine.c, LOC_* in pins_config.h):
   candidates GNSS (fresh fix), Wi-Fi place match, last known; effective
   error = accuracy, grown with age (walking pace) for positions that are
   not current; smallest wins; switching needs the new source to be
   clearly better (hysteresis). Stale positions are never shown as fresh.
   Runs in the browser too because the dashboard can match Wi-Fi places
   even when the device cannot read them.
   ========================================================= */

const WALK_MPS = 1.4;              // LOC_WALK_MPS
const MAX_LAST_KNOWN_M = 5000;     // LOC_MAX_LAST_KNOWN_M
const SWITCH_RATIO = 0.7;          // LOC_SWITCH_RATIO

// LOC_GNSS_*_SNR: weak satellite signal (indoors, near buildings) means
// reflections that HDOP-based accuracy does not show.
function gnssSignalFactor(snr) {
  if (snr == null) return 1;
  if (snr < 25) return 5;
  if (snr < 30) return 3;
  if (snr < 35) return 1.5;
  return 1;
}

export const SOURCE_LABEL = {
  gnss: "GPS",
  wifi: "Wi-Fi",
  last_known: "Last known"
};

export function createLocationEngine() {
  let lastSource = null;

  return {
    // t: telemetry with gpsFix, lat/lng, accuracyM, fixAgeSec, speed,
    // course, wifiMatch (device or dashboard), timestamp.
    update(t) {
      if (!t?.timestamp) {
        lastSource = null;
        return null;
      }
      const candidates = {};

      if (t.gpsFix && t.lat != null) {
        const acc = (t.accuracyM ?? 15) * gnssSignalFactor(t.gnss?.snrAvg);
        candidates.gnss = {
          source: "gnss",
          fresh: true,
          lat: t.lat,
          lng: t.lng,
          accuracyM: Math.round(acc),
          confidence: Math.max(0.3, Math.min(0.99, 1 - acc / 60)),
          ageSec: t.fixAgeSec ?? 0,
          speed: t.speed,
          course: t.course,
          error: acc
        };
      }

      if (t.wifiMatch) {
        const m = t.wifiMatch;
        const age = t.wifi?.scanAgeSec ?? 0;
        candidates.wifi = {
          source: "wifi",
          fresh: true,
          lat: m.lat,
          lng: m.lng,
          accuracyM: m.accuracyM,
          confidence: m.confidence,
          ageSec: age,
          place: m.place,
          exact: m.exact,
          by: m.by,
          error: m.accuracyM + WALK_MPS * age
        };
      }

      if (t.hasLocation && t.lat != null) {
        const age = t.fixAgeSec ?? 0;
        const acc = Math.min(MAX_LAST_KNOWN_M, (t.accuracyM ?? 15) + WALK_MPS * age);
        candidates.last_known = {
          source: "last_known",
          fresh: false,
          lat: t.lat,
          lng: t.lng,
          accuracyM: Math.round(acc),
          confidence: 0.2,
          ageSec: age,
          error: acc
        };
      }

      const list = Object.values(candidates);
      if (!list.length) {
        lastSource = null;
        return null;
      }
      let best = list.reduce((a, b) => (b.error < a.error ? b : a));
      const prev = lastSource && candidates[lastSource];
      if (prev && prev !== best && best.error > prev.error * SWITCH_RATIO) best = prev;
      lastSource = best.source;
      return { ...best, candidates };
    }
  };
}
