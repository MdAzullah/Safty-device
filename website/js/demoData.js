/* =========================================================
   DEMO DATA LAYER
   Provides static/simulated safety device telemetry for the
   frontend dashboard prototype.

   Architecture Note:
   In future hardware phases, this file can be seamlessly
   replaced by `deviceDataService.js` without altering the UI logic.
   ========================================================= */

import { APP_CONFIG } from "./config.js";
import { centroid } from "./services/geometry.js";

// Initial Demo Device State
export const demoDevice = {
  id: APP_CONFIG.device.id,
  name: APP_CONFIG.device.name,
  phone: APP_CONFIG.device.phone,
  status: "Online",
  battery: 54,
  speed: 9.9,
  signal: "Good",
  network: "Wi-Fi",
  wifiRssi: -58,
  gpsEnabled: true,
  gpsFix: true,
  hasLocation: true,
  fixAgeSec: 1,
  modemOk: true,
  simReady: true,
  gsmRegistered: true,
  gsmCsq: 18,
  satellites: 9,
  satsInView: 17,
  fixType: "3D",
  accuracyM: 4,
  source: "gnss",
  moving: true,
  wifi: null,
  wifiFix: null,
  gnss: {
    systems: [{ label: "GPS", used: 6, view: 10 }, { label: "BeiDou", used: 3, view: 7 }],
    tracked: 14,
    snrAvg: 36,
    snrMax: 42
  },
  hdop: 1.1,
  charging: false,
  batteryLow: false,
  heartbeatSec: 3,
  uptimeSec: 5400,
  fw: "demo",
  diag: {
    resetReason: "power_on",
    bootCount: 12,
    heapFree: 172000,
    heapMin: 148000,
    uploadsOk: 1078,
    uploadsFailed: 2,
    wifiReconnects: 1,
    timeSynced: true
  },
  lat: 28.61621,
  lng: 77.20796,
  timestamp: Date.now()
};

// Initial Demo History Points (Past breadcrumb trail)
const demoHistoryPoints = [
  { lat: 28.61340, lng: 77.20540, timestamp: Date.now() - 15 * 60 * 1000, battery: 58, speed: 12.4, signal: "Good" },
  { lat: 28.61420, lng: 77.20610, timestamp: Date.now() - 12 * 60 * 1000, battery: 57, speed: 10.1, signal: "Good" },
  { lat: 28.61490, lng: 77.20680, timestamp: Date.now() - 9 * 60 * 1000, battery: 56, speed: 8.5, signal: "Good" },
  { lat: 28.61560, lng: 77.20730, timestamp: Date.now() - 6 * 60 * 1000, battery: 55, speed: 9.2, signal: "Weak" },
  { lat: 28.61600, lng: 77.20770, timestamp: Date.now() - 3 * 60 * 1000, battery: 54, speed: 9.8, signal: "Good" },
  { lat: 28.61621, lng: 77.20796, timestamp: Date.now(), battery: 54, speed: 9.9, signal: "Good" }
];

// Safe zones kept in memory; the demo device does not report a geofence
// state, so the dashboard evaluates the zones itself.
let demoZones = [
  { id: "demo-home", name: "Home", type: "circle", lat: 28.6152, lng: 77.2068, radiusM: 300, enabled: true }
];

// Earlier days for the history view: a school-run style walk every
// 10 minutes from 07:30 to 18:30 local time on each of the last 4 days.
function buildPastDays() {
  const points = [];
  const midnight = new Date();
  midnight.setHours(0, 0, 0, 0);
  for (let day = 4; day >= 0; day--) {
    const start = midnight.getTime() - day * 86400000;
    for (let minute = 7.5 * 60; minute <= 18.5 * 60; minute += 10) {
      const ts = start + minute * 60000;
      if (ts > Date.now() - 20 * 60000) break; // the live points cover the last minutes
      const phase = (minute - 450) / 660; // 0..1 over the day
      const out = Math.sin(phase * Math.PI); // away from home and back
      points.push({
        key: `demo-${ts}`,
        lat: +(28.6152 + out * 0.012 + Math.sin(minute / 37 + day) * 0.0008).toFixed(5),
        lng: +(77.2068 + out * 0.009 + Math.cos(minute / 29 + day) * 0.0008).toFixed(5),
        timestamp: ts,
        battery: 90 - Math.round(phase * 40),
        speed: +(3 + Math.abs(Math.sin(minute / 11)) * 9).toFixed(1)
      });
    }
  }
  return points;
}

const pastPoints = buildPastDays();

const trailWindowMs = () => (APP_CONFIG.map.trailHours || 24) * 3600000;
const trailPoints = () => {
  const cutoff = Date.now() - trailWindowMs();
  return [...pastPoints, ...demoHistoryPoints].filter((p) => p.timestamp >= cutoff);
};

// Demo Wi-Fi: the device "hears" these networks; one place is recorded.
const DEMO_APS = ["a4f33b41ffd6", "c0ffee000102", "3c84f1a0b0c0", "e8de27aa5511", "60a4b7123456"];
export function demoScan(offset = 0) {
  return DEMO_APS.map((b, i) => ({ bssid: b, rssi: -48 - i * 7 + offset + Math.round(Math.random() * 4 - 2), channel: [1, 6, 11, 6, 1][i] }));
}
let demoPlaces = [
  {
    id: "demo-place-home",
    name: "Home",
    lat: 28.6152,
    lng: 77.2068,
    radiusM: 15,
    samples: 4,
    aps: DEMO_APS.map((b, i) => ({ bssid: b, mean: -48 - i * 7, std: 2, seen: 4 })),
    createdAt: Date.now() - 86400000
  }
];

let listeners = {
  telemetry: [],
  history: [],
  sos: [],
  geofences: [],
  places: []
};

let simTimer = null;

const emitZones = () => listeners.geofences.forEach((cb) => cb(demoZones.map((z) => ({ ...z }))));

export const demoDataService = {
  getDeviceState() {
    return { ...demoDevice };
  },

  getHistory() {
    return trailPoints();
  },

  onTelemetry(callback) {
    listeners.telemetry.push(callback);
    callback({ ...demoDevice });
  },

  onHistory(callback) {
    listeners.history.push(callback);
    callback(trailPoints());
  },

  onSOS(callback) {
    listeners.sos.push(callback);
  },

  onPlaces(callback) {
    listeners.places.push(callback);
    callback(demoPlaces.map((p) => ({ ...p })));
  },

  async savePlace({ name, lat, lng, radiusM = 15, samples, apsText }) {
    const aps = apsText.split(";").map((e) => {
      const [bssid, mean, std, seen] = e.split("/");
      return { bssid, mean: Number(mean), std: Number(std), seen: Number(seen) };
    });
    demoPlaces = [...demoPlaces, { id: `demo-place-${Date.now()}`, name, lat, lng, radiusM, samples, aps, createdAt: Date.now() }];
    listeners.places.forEach((cb) => cb(demoPlaces.map((p) => ({ ...p }))));
    return true;
  },

  async loadSettings() {
    return { historyDays: 30 };
  },

  async saveSettings() {
    return true;
  },

  async purgeHistory() {
    return 0;
  },

  async deletePlace(id) {
    demoPlaces = demoPlaces.filter((p) => p.id !== id);
    listeners.places.forEach((cb) => cb(demoPlaces.map((p) => ({ ...p }))));
    return true;
  },

  onGeofences(callback) {
    listeners.geofences.push(callback);
    callback(demoZones.map((z) => ({ ...z })));
  },

  async saveGeofence(zone) {
    const polygon = zone.type === "polygon";
    const clean = {
      name: String(zone.name || "Safe zone").slice(0, 24),
      type: polygon ? "polygon" : "circle",
      ...(polygon
        ? { points: zone.points.map((p) => [...p]), ...centroid(zone.points), radiusM: undefined }
        : { lat: zone.lat, lng: zone.lng, radiusM: Math.round(zone.radiusM), points: undefined }),
      enabled: zone.enabled !== false
    };
    if (zone.id) {
      demoZones = demoZones.map((z) => (z.id === zone.id ? { ...z, ...clean } : z));
    } else {
      demoZones = [...demoZones, { id: `demo-${Date.now()}`, ...clean }];
    }
    emitZones();
    return true;
  },

  async setGeofenceEnabled(id, enabled) {
    demoZones = demoZones.map((z) => (z.id === id ? { ...z, enabled } : z));
    emitZones();
    return true;
  },

  async deleteGeofence(id) {
    demoZones = demoZones.filter((z) => z.id !== id);
    emitZones();
    return true;
  },

  startSimulation() {
    if (simTimer) return;
    simTimer = setInterval(() => {
      // Subtle realistic micro-movement for dynamic live dashboard demo
      const latDelta = (Math.random() - 0.48) * 0.0003;
      const lngDelta = (Math.random() - 0.48) * 0.0003;

      demoDevice.lat = +(demoDevice.lat + latDelta).toFixed(5);
      demoDevice.lng = +(demoDevice.lng + lngDelta).toFixed(5);
      demoDevice.timestamp = Date.now();
      demoDevice.speed = +(Math.random() * 8 + 4).toFixed(1);
      demoDevice.wifi = { scan: demoScan(), scanAgeSec: 2, count: DEMO_APS.length, places: "unavailable" };
      demoDevice.signal = Math.random() > 0.1 ? "Good" : "Weak";

      const newPoint = {
        lat: demoDevice.lat,
        lng: demoDevice.lng,
        timestamp: demoDevice.timestamp,
        battery: demoDevice.battery,
        speed: demoDevice.speed,
        signal: demoDevice.signal
      };

      demoHistoryPoints.push(newPoint);
      if (demoHistoryPoints.length > (APP_CONFIG.map.maxTrailPoints || 6000)) {
        demoHistoryPoints.shift();
      }

      listeners.telemetry.forEach((cb) => cb({ ...demoDevice }));
      listeners.history.forEach((cb) => cb(trailPoints()));
    }, APP_CONFIG.MOCK_PING_INTERVAL_MS);
  },

  async loadHistoryRange(startMs, endMs) {
    return [...pastPoints, ...demoHistoryPoints]
      .filter((p) => p.timestamp >= startMs && p.timestamp < endMs)
      .sort((a, b) => a.timestamp - b.timestamp);
  },

  stopSimulation() {
    if (simTimer) {
      clearInterval(simTimer);
      simTimer = null;
    }
  },

  // Plays the firmware 1.3 sequence: SMS, ringing, answered, ended.
  triggerSimulatedSOS() {
    const base = {
      active: true,
      eventId: `demo-${Date.now()}`,
      deviceName: demoDevice.name,
      timestamp: Date.now(),
      locationSource: "current",
      lat: demoDevice.lat,
      lng: demoDevice.lng
    };
    const steps = [
      [0, { stage: "triggered" }],
      [1500, { stage: "in_progress", smsSent: true, callState: "dialing", callGuardian: 1 }],
      [3500, { stage: "in_progress", smsSent: true, callState: "ringing", callGuardian: 1 }],
      [7000, { stage: "in_progress", smsSent: true, callState: "answered", callAnswered: true, callGuardian: 1 }],
      [12000, { stage: "completed", smsSent: true, callStarted: true, callState: "ended", callAnswered: true, callGuardian: 1, callDurationSec: 5 }]
    ];
    steps.forEach(([delay, fields]) => {
      setTimeout(() => listeners.sos.forEach((cb) => cb({ ...base, ...fields })), delay);
    });
  }
};
