/* =========================================================
   WI-FI LOCATOR — indoor position from nearby Wi-Fi (fingerprinting)
   Same algorithm and thresholds as the firmware (wifi_locator.c,
   WIFI_FP_* in pins_config.h): weighted k-nearest neighbours on RSSI
   against reference points recorded by a guardian ("places").

   Formats (compact strings so the firmware can parse them):
     scan  "aabbccddeeff/-61/6;..."     BSSID / RSSI dBm / channel
     place "aabbccddeeff/-55/3/4;..."   BSSID / mean / std / times seen
   ========================================================= */

export const FP = {
  missingDbm: -100,
  unexpectedDbm: -75,
  minCommon: 2,
  minOverlap: 0.4,
  k: 3,
  goodDb: 6,
  spanDb: 18,
  exactConfidence: 0.7,
  exactMinCommon: 3,
  nearConfidence: 0.4,
  maxScanAgeSec: 150,      // WIFI_SCAN_MAX_AGE_MS
  maxRefAps: 15,
  weakDbm: -95,            // AP weight: (mean - weakDbm) / weightSpanDb, clamped
  weightSpanDb: 35,
  minWeight: 0.15,
  mergeWindowSec: 45,      // last scans merged when this close together
  surveyScans: 4,
  minSurveyScans: 3
};

export function parseScan(text) {
  if (typeof text !== "string" || !text) return [];
  return text.split(";").map((entry) => {
    const [bssid, rssi, channel] = entry.split("/");
    return { bssid: (bssid || "").toLowerCase(), rssi: Number(rssi), channel: Number(channel) };
  }).filter((o) => /^[0-9a-f]{12}$/.test(o.bssid) && Number.isFinite(o.rssi));
}

export function parseRefAps(text) {
  if (typeof text !== "string" || !text) return [];
  return text.split(";").map((entry) => {
    const [bssid, mean, std, seen] = entry.split("/");
    return { bssid: (bssid || "").toLowerCase(), mean: Number(mean), std: Number(std) || 0, seen: Number(seen) || 1 };
  }).filter((a) => /^[0-9a-f]{12}$/.test(a.bssid) && Number.isFinite(a.mean));
}

// Strong access points count fully; weak, distant ones (which come and go
// between scans) count little, so missing them barely changes the score.
export function apWeight(dbm) {
  return Math.min(1, Math.max(FP.minWeight, (dbm - FP.weakDbm) / FP.weightSpanDb));
}

// Union of recent scans: an AP heard in either counts, RSSI averaged where
// heard in several. A single scan often misses weak APs.
export function mergeScans(scans) {
  const byAp = new Map();
  scans.forEach((scan) => scan.forEach(({ bssid, rssi, channel }) => {
    const e = byAp.get(bssid) || { bssid, sum: 0, n: 0, channel };
    e.sum += rssi;
    e.n += 1;
    byAp.set(bssid, e);
  }));
  return [...byAp.values()].map((e) => ({ bssid: e.bssid, rssi: Math.round(e.sum / e.n), channel: e.channel }));
}

// Keeps the device's last distinct scans (the same scan is repeated in
// every upload until the next one) and returns them merged.
export function createScanBuffer() {
  let scans = []; // { key, scan, at }
  return {
    add(wifi, nowMs) {
      if (!wifi?.scan?.length) return [];
      const key = wifi.scan.map((o) => `${o.bssid}${o.rssi}`).join(",");
      const at = nowMs - (wifi.scanAgeSec ?? 0) * 1000;
      if (!scans.length || scans[scans.length - 1].key !== key) scans.push({ key, scan: wifi.scan, at });
      const newest = scans[scans.length - 1].at;
      scans = scans.filter((s) => newest - s.at <= FP.mergeWindowSec * 1000).slice(-2);
      return mergeScans(scans.map((s) => s.scan));
    },
    clear() {
      scans = [];
    }
  };
}

export function formatBssid(hex) {
  return hex.match(/../g).join(":");
}

// Combines survey scans into one reference: access points heard in at
// least half of the scans, strongest 15, with mean and spread of RSSI.
export function aggregateSurvey(scans) {
  const byAp = new Map();
  scans.forEach((scan) => scan.forEach(({ bssid, rssi }) => {
    if (!byAp.has(bssid)) byAp.set(bssid, []);
    byAp.get(bssid).push(rssi);
  }));
  const needed = Math.max(1, Math.ceil(scans.length / 2));
  const aps = [...byAp.entries()]
    .filter(([, values]) => values.length >= needed)
    .map(([bssid, values]) => {
      const mean = values.reduce((a, b) => a + b, 0) / values.length;
      const std = Math.sqrt(values.reduce((a, b) => a + (b - mean) ** 2, 0) / values.length);
      return { bssid, mean: Math.round(mean), std: Math.round(std), seen: values.length };
    })
    .sort((a, b) => b.mean - a.mean)
    .slice(0, FP.maxRefAps);
  return {
    aps,
    text: aps.map((a) => `${a.bssid}/${a.mean}/${a.std}/${a.seen}`).join(";")
  };
}

// Scores every reference; returns the match (or null) and the candidates
// (for the developer page).
export function matchScan(scan, refs) {
  const candidates = [];
  refs.forEach((ref) => {
    if (!ref.aps?.length) return;
    const obs = new Map(scan.map((o) => [o.bssid, o.rssi]));
    const seen = new Set();
    let common = 0;
    let commonWeight = 0;
    let totalWeight = 0;
    let sumsq = 0;
    let terms = 0;
    ref.aps.forEach((ap) => {
      const w = apWeight(ap.mean);
      let o = FP.missingDbm;
      if (obs.has(ap.bssid)) {
        o = obs.get(ap.bssid);
        seen.add(ap.bssid);
        common += 1;
        commonWeight += w;
      }
      totalWeight += w;
      sumsq += w * (o - ap.mean) ** 2;
      terms += w;
    });
    scan.forEach((o) => {
      if (!seen.has(o.bssid) && o.rssi > FP.unexpectedDbm) {
        const w = 0.5 * apWeight(o.rssi);
        sumsq += w * (o.rssi - FP.missingDbm) ** 2;
        terms += w;
      }
    });
    const overlap = totalWeight ? commonWeight / totalWeight : 0;
    const distance = Math.sqrt(sumsq / terms);
    candidates.push({ ref, common, overlap, distance, usable: common >= FP.minCommon && overlap >= FP.minOverlap });
  });

  const usable = candidates.filter((c) => c.usable).sort((a, b) => a.distance - b.distance);
  candidates.sort((a, b) => a.distance - b.distance);
  if (!usable.length) return { match: null, candidates };

  const top = usable.slice(0, FP.k);
  const weight = (c) => 1 / (c.distance + 1);
  const wsum = top.reduce((s, c) => s + weight(c), 0);
  const lat = top.reduce((s, c) => s + c.ref.lat * weight(c), 0) / wsum;
  const lng = top.reduce((s, c) => s + c.ref.lng * weight(c), 0) / wsum;

  let bestName = top[0].ref.name;
  let bestWeight = 0;
  let bestRef = top[0].ref;
  top.forEach((c) => {
    const w = top.filter((d) => d.ref.name === c.ref.name).reduce((s, d) => s + weight(d), 0);
    if (w > bestWeight) {
      bestWeight = w;
      bestName = c.ref.name;
      bestRef = c.ref;
    }
  });

  const confDistance = Math.min(1, Math.max(0, 1 - (top[0].distance - FP.goodDb) / FP.spanDb));
  const confidence = confDistance * top[0].overlap * (bestWeight / wsum);
  if (confidence < FP.nearConfidence) return { match: null, candidates };

  const exact = confidence >= FP.exactConfidence && top[0].common >= FP.exactMinCommon;
  return {
    match: {
      place: bestName,
      lat,
      lng,
      exact,
      confidence,
      common: top[0].common,
      distanceDb: top[0].distance,
      accuracyM: exact ? bestRef.radiusM || 15 : Math.round(15 + (1 - confidence) * 60),
      by: "dashboard"
    },
    candidates
  };
}
