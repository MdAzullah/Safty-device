/* =========================================================
   LIVE DATA SERVICE — Guardian Beacon Cloud Backend Adapter
   Streams device telemetry, history, and SOS from Firebase Realtime
   Database. Device listeners are attached only while a guardian is
   signed in (database rules require auth) and are re-attached on every
   sign-in, so data appears without a page refresh.

   Freshness (Online -> Stale -> Offline) is evaluated with Firebase server
   time at the exact moment each threshold passes, and again whenever the
   tab becomes visible or the network returns, so background-tab timer
   throttling cannot delay it.
   ========================================================= */

import { APP_CONFIG } from "../config.js";
import { MAX_POLYGON_POINTS, centroid } from "./geometry.js";
import { parseRefAps, parseScan } from "./wifiLocator.js";

const listeners = {
  telemetry: [],
  history: [],
  sos: [],
  sosCleared: [],
  parentLocation: [],
  connection: [],
  geofences: [],
  geofenceAlert: [],
  geofenceAlertCleared: [],
  geofenceEvents: [],
  places: []
};

function baseState() {
  return {
    id: APP_CONFIG.device.id,
    name: APP_CONFIG.device.name,
    phone: APP_CONFIG.device.phone,
    status: "Waiting",
    lat: null,
    lng: null,
    hasLocation: false,
    gpsFix: false,
    gpsEnabled: null,
    fixAgeSec: null,
    speed: null,
    course: null,
    satellites: null,
    satsInView: null,
    fixType: null,
    accuracyM: null,
    source: null,
    moving: null,
    wifi: null,
    wifiFix: null,
    gnss: null,
    hdop: null,
    battery: null,
    batteryMv: null,
    charging: null,
    noBattery: false,
    batteryLow: false,
    signal: null,
    gsmCsq: null,
    simReady: null,
    simStatus: null,
    gsmRegistered: null,
    modemOk: null,
    network: null,
    wifiRssi: null,
    fw: null,
    uptimeSec: null,
    heartbeatSec: null,
    diag: null,
    sosActive: false,
    geofence: null,
    raw: null,
    timestamp: null
  };
}

// Device-reported safe-zone state; null for firmware without geofencing.
function normalizeGeofenceState(value) {
  if (!value || typeof value !== "object" || typeof value.state !== "string") return null;
  return {
    state: value.state,
    zone: toText(value.zone),
    distanceM: toNumber(value.distanceM)
  };
}

// Polygon corners are stored flat ([lat, lng, lat, lng, ...]) so the
// firmware can parse them without a JSON library.
function polygonPoints(flat) {
  const values = Array.isArray(flat) ? flat : Object.values(flat || {});
  const points = [];
  for (let i = 0; i + 1 < values.length; i += 2) {
    const lat = toNumber(values[i]);
    const lng = toNumber(values[i + 1]);
    if (!validCoordinates(lat, lng)) return null;
    points.push([lat, lng]);
  }
  return points.length >= 3 && points.length <= MAX_POLYGON_POINTS ? points : null;
}

// Per-system satellites and signal strength (firmware 1.3.1+).
const GNSS_SYSTEMS = [["gps", "GPS"], ["bds", "BeiDou"], ["glo", "GLONASS"], ["gal", "Galileo"], ["other", "Other"]];

function normalizeGnss(value) {
  if (!value || typeof value !== "object") return null;
  const systems = GNSS_SYSTEMS
    .map(([key, label]) => ({ label, used: toNumber(value[`${key}Used`]), view: toNumber(value[`${key}View`]) }))
    .filter((s) => s.view != null || s.used != null);
  return {
    systems,
    tracked: toNumber(value.tracked),
    snrAvg: toNumber(value.snrAvg),
    snrMax: toNumber(value.snrMax)
  };
}

// Nearby Wi-Fi uploaded by the device (firmware 1.5+).
function normalizeWifi(value) {
  if (!value || typeof value !== "object") return null;
  return {
    scan: parseScan(value.scan),
    scanAgeSec: toNumber(value.scanAgeSec),
    count: toNumber(value.count),
    places: toText(value.places)
  };
}

// The device's own Wi-Fi match (when it can read the places).
function normalizeWifiFix(value) {
  if (!value || typeof value !== "object") return null;
  const lat = toNumber(value.lat);
  const lng = toNumber(value.lng);
  if (!validCoordinates(lat, lng)) return null;
  return {
    place: toText(value.place) || "Place",
    lat,
    lng,
    accuracyM: toNumber(value.accuracyM),
    confidence: toNumber(value.confidence),
    exact: value.exact === true,
    by: "device"
  };
}

function placeList(data) {
  return Object.entries(data || {}).map(([id, p]) => {
    const lat = toNumber(p?.lat);
    const lng = toNumber(p?.lng);
    if (!validCoordinates(lat, lng)) return null;
    return {
      id,
      name: toText(p.name) || "Place",
      lat,
      lng,
      radiusM: toNumber(p.radiusM) || 15,
      samples: toNumber(p.samples),
      aps: parseRefAps(p.aps),
      createdAt: normalizeTimestamp(p.createdAt)
    };
  }).filter(Boolean).sort((a, b) => a.name.localeCompare(b.name) || (a.createdAt || 0) - (b.createdAt || 0));
}

function normalizeZone(id, zone) {
  const base = {
    id,
    name: toText(zone?.name) || "Safe zone",
    enabled: zone?.enabled !== false
  };

  if (zone?.type === "polygon") {
    const points = polygonPoints(zone.points);
    if (!points) return null;
    return { ...base, type: "polygon", points, ...centroid(points) };
  }

  const lat = toNumber(zone?.lat);
  const lng = toNumber(zone?.lng);
  const radiusM = toNumber(zone?.radiusM);
  if (!validCoordinates(lat, lng) || radiusM == null || radiusM <= 0) return null;
  return { ...base, type: "circle", lat, lng, radiusM };
}

function zoneList(data) {
  return Object.entries(data || {})
    .map(([id, zone]) => normalizeZone(id, zone))
    .filter(Boolean)
    .sort((a, b) => a.name.localeCompare(b.name));
}

let liveState = baseState();
let historyByKey = new Map();
let connection = { state: "connecting", message: "Connecting…" };

let serverOffsetMs = 0;
let freshnessTimers = [];
let pollTimers = [];
let activeRefs = [];
let parentLocationRef = null;
let sosIsActive = false;
let geofenceAlertActive = false;
let historyFlushPending = false;
let lifecycleBound = false;

const deviceId = () => APP_CONFIG.device.id;
const trailMs = () => (APP_CONFIG.map.trailHours || 24) * 3600 * 1000;
const maxTrailPoints = () => APP_CONFIG.map.maxTrailPoints || 6000;
let historyPruneTimer = null;

// History keys are Firebase push IDs (server POST, or made by the device
// from SNTP time): the first 8 characters encode the time in milliseconds,
// so a key range selects a time range without an index and without
// downloading older points.
const PUSH_CHARS = "-0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ_abcdefghijklmnopqrstuvwxyz";

export function pushKeyForTime(ms) {
  let key = "";
  let t = Math.max(0, Math.floor(ms));
  for (let i = 0; i < 8; i++) {
    key = PUSH_CHARS[t % 64] + key;
    t = Math.floor(t / 64);
  }
  return key;
}

function emit(type, payload) {
  listeners[type].forEach((cb) => cb(payload));
}

function setConnection(state, message) {
  if (connection.state === state && connection.message === message) return;
  connection = { state, message };
  emit("connection", { ...connection });
}

function normalizeTimestamp(value) {
  const timestamp = typeof value === "number" ? value : Number(value);
  if (value == null || !Number.isFinite(timestamp) || timestamp <= 0) return null;
  // Only Unix-epoch milliseconds are wall-clock times; old firmware sent uptime.
  return timestamp >= 1000000000000 ? timestamp : null;
}

function toNumber(value) {
  if (value == null || value === "") return null;
  const n = Number(value);
  return Number.isFinite(n) ? n : null;
}

function toBool(value) {
  return typeof value === "boolean" ? value : null;
}

function toText(value) {
  return typeof value === "string" ? value : null;
}

function validCoordinates(lat, lng) {
  return lat != null && lng != null &&
    lat >= -90 && lat <= 90 && lng >= -180 && lng <= 180 &&
    !(lat === 0 && lng === 0);
}

// Thresholds adapt to the heartbeat interval the device reports.
function thresholds(state) {
  const heartbeatMs = (state.heartbeatSec || 10) * 1000;
  return {
    staleMs: Math.max(APP_CONFIG.backend?.staleAfterMs || 9000, heartbeatMs * 1.8),
    offlineMs: Math.max(APP_CONFIG.backend?.offlineTimeoutMs || 15000, heartbeatMs * 3)
  };
}

function computeStatus(state) {
  if (!state.timestamp) return state.status === "Waiting" ? "Waiting" : "Offline";
  const age = Math.max(0, serverNow() - state.timestamp);
  const { staleMs, offlineMs } = thresholds(state);
  if (age > offlineMs) return "Offline";
  if (age > staleMs) return "Stale";
  return "Online";
}

export function serverNow() {
  return Date.now() + serverOffsetMs;
}

function publishTelemetry() {
  emit("telemetry", { ...liveState });
}

// Re-evaluates status; emits only when it changed, then arms timers for
// the next threshold crossing.
function refreshFreshness() {
  freshnessTimers.forEach(clearTimeout);
  freshnessTimers = [];

  const status = computeStatus(liveState);
  if (status !== liveState.status) {
    liveState = { ...liveState, status };
    publishTelemetry();
  }

  if (!liveState.timestamp) return;
  const age = serverNow() - liveState.timestamp;
  const { staleMs, offlineMs } = thresholds(liveState);
  [staleMs, offlineMs].forEach((limit) => {
    if (age <= limit) {
      freshnessTimers.push(setTimeout(refreshFreshness, limit - age + 50));
    }
  });
}

function bindLifecycle() {
  if (lifecycleBound || typeof document === "undefined") return;
  lifecycleBound = true;
  document.addEventListener("visibilitychange", () => {
    if (document.visibilityState === "visible") refreshFreshness();
  });
  window.addEventListener("online", refreshFreshness);
  window.addEventListener("focus", refreshFreshness);
}

function sortPoints(points) {
  return points.sort((a, b) => (a.timestamp || 0) - (b.timestamp || 0) || (a.key < b.key ? -1 : 1));
}

function historyList() {
  return sortPoints([...historyByKey.values()]).slice(-maxTrailPoints());
}

// Drops points that aged out of the trail window (checked every minute).
function pruneHistory() {
  const cutoff = serverNow() - trailMs();
  let removed = false;
  historyByKey.forEach((point, key) => {
    if (point.timestamp && point.timestamp < cutoff) {
      historyByKey.delete(key);
      removed = true;
    }
  });
  if (removed) scheduleHistoryEmit();
}

// Child events arrive one by one; deliver them to the UI once per frame.
function scheduleHistoryEmit() {
  if (historyFlushPending) return;
  historyFlushPending = true;
  const flush = () => {
    historyFlushPending = false;
    emit("history", historyList());
  };
  if (typeof requestAnimationFrame === "function") requestAnimationFrame(flush);
  else setTimeout(flush, 0);
}

function normalizePoint(key, point) {
  const lat = toNumber(point?.lat);
  const lng = toNumber(point?.lng);
  if (!validCoordinates(lat, lng)) return null;
  return {
    key,
    lat,
    lng,
    speed: toNumber(point?.speed),
    hdop: toNumber(point?.hdop),
    battery: toNumber(point?.battery),
    timestamp: normalizeTimestamp(point?.timestamp)
  };
}

function friendlyError(error, path) {
  if (error?.code === "PERMISSION_DENIED" || /permission/i.test(error?.message || "")) {
    return `Permission denied reading ${path}. Check this account and the Realtime Database rules.`;
  }
  return `Could not read ${path}: ${error?.message || error}`;
}

export const liveDataService = {
  getDeviceState() {
    return { ...liveState };
  },

  getHistory() {
    return historyList();
  },

  serverNow,

  onTelemetry(callback) {
    listeners.telemetry.push(callback);
    callback({ ...liveState });
  },

  onHistory(callback) {
    listeners.history.push(callback);
    callback(historyList());
  },

  onSOS(callback) {
    listeners.sos.push(callback);
  },

  onSOSCleared(callback) {
    listeners.sosCleared.push(callback);
  },

  onParentLocation(callback) {
    listeners.parentLocation.push(callback);
  },

  onConnection(callback) {
    listeners.connection.push(callback);
    callback({ ...connection });
  },

  onGeofences(callback) {
    listeners.geofences.push(callback);
  },

  onGeofenceAlert(callback) {
    listeners.geofenceAlert.push(callback);
  },

  onGeofenceAlertCleared(callback) {
    listeners.geofenceAlertCleared.push(callback);
  },

  onGeofenceEvents(callback) {
    listeners.geofenceEvents.push(callback);
  },

  onPlaces(callback) {
    listeners.places.push(callback);
  },

  start() {
    bindLifecycle();
    const hasSdk = window.firebase && firebase.apps?.length > 0 && APP_CONFIG.backend?.firebase?.apiKey;

    if (hasSdk) {
      this.initFirebaseSdk();
    } else {
      const dbUrl = (APP_CONFIG.backend?.firebase?.databaseURL || "").replace(/\/+$/, "");
      if (dbUrl) {
        console.warn("Firebase SDK unavailable; using anonymous REST polling. Protected database rules will deny it.");
        this.initRestPolling(dbUrl);
      } else {
        setConnection("error", "No database URL configured in js/config.js");
      }
    }
  },

  // -------------------------------------------------------
  // Firebase SDK (primary)
  // -------------------------------------------------------

  initFirebaseSdk() {
    const db = firebase.database();

    db.ref(".info/serverTimeOffset").on("value", (snap) => {
      serverOffsetMs = Number(snap.val()) || 0;
      refreshFreshness();
    });

    db.ref(".info/connected").on("value", (snap) => {
      if (snap.val() === false && firebase.auth().currentUser) {
        setConnection("connecting", "Reconnecting to Firebase…");
      } else if (snap.val() === true && connection.state === "connecting" && activeRefs.length) {
        setConnection("live", "Connected");
      }
    });

    firebase.auth().onAuthStateChanged((user) => {
      this.detachDeviceListeners();
      this.detachParentListener();

      if (!user) {
        liveState = baseState();
        historyByKey = new Map();
        sosIsActive = false;
        geofenceAlertActive = false;
        refreshFreshness();
        publishTelemetry();
        emit("history", []);
        emit("sosCleared", null);
        emit("geofences", []);
        emit("geofenceEvents", []);
        emit("places", []);
        emit("geofenceAlertCleared", null);
        setConnection("signed-out", "Sign in to view live device data");
        return;
      }

      setConnection("connecting", "Connecting to device feed…");
      this.attachDeviceListeners(db);
      this.attachParentListener(db, user);
    });
  },

  attachDeviceListeners(db) {
    const base = `devices/${deviceId()}`;
    const onError = (path) => (error) => {
      console.error(`Firebase listener for ${path} cancelled:`, error);
      setConnection("denied", friendlyError(error, path));
    };

    const live = db.ref(`${base}/live`);
    live.on("value", (snap) => {
      const data = snap.val();
      this.processTelemetry(data);
      setConnection("live", data
        ? "Connected"
        : `Connected. Waiting for the first heartbeat from ${deviceId()}…`);
    }, onError(`${base}/live`));
    activeRefs.push(live);

    // Child events deliver only what changed: one new point per update
    // instead of the whole window. Only the trail window is downloaded.
    historyByKey = new Map();
    const history = db.ref(`${base}/history`).orderByKey().startAt(pushKeyForTime(serverNow() - trailMs()));
    history.on("child_added", (snap) => {
      const point = normalizePoint(snap.key, snap.val());
      if (point) {
        historyByKey.set(snap.key, point);
        scheduleHistoryEmit();
      }
    }, onError(`${base}/history`));
    history.on("child_removed", (snap) => {
      if (historyByKey.delete(snap.key)) scheduleHistoryEmit();
    });
    activeRefs.push(history);
    // An empty history never fires child_added; make the empty state visible.
    scheduleHistoryEmit();
    clearInterval(historyPruneTimer);
    historyPruneTimer = setInterval(pruneHistory, 60000);

    const sos = db.ref(`${base}/sos_alert`);
    sos.on("value", (snap) => this.processSosSnapshot(snap.val()), onError(`${base}/sos_alert`));
    activeRefs.push(sos);

    const zones = db.ref(`${base}/geofences`);
    zones.on("value", (snap) => emit("geofences", zoneList(snap.val())), onError(`${base}/geofences`));
    activeRefs.push(zones);

    const places = db.ref(`${base}/places`);
    places.on("value", (snap) => emit("places", placeList(snap.val())), onError(`${base}/places`));
    activeRefs.push(places);

    const zoneAlert = db.ref(`${base}/geofence_alert`);
    zoneAlert.on("value", (snap) => this.processGeofenceAlert(snap.val()), onError(`${base}/geofence_alert`));
    activeRefs.push(zoneAlert);

    const zoneEvents = db.ref(`${base}/geofence_events`).limitToLast(5);
    zoneEvents.on("value", (snap) => {
      const events = Object.entries(snap.val() || {}).map(([key, e]) => ({
        key,
        type: e?.type === "enter" ? "enter" : "exit",
        zone: toText(e?.zone) || "Safe zone",
        lat: toNumber(e?.lat),
        lng: toNumber(e?.lng),
        timestamp: normalizeTimestamp(e?.timestamp),
        detectedAgoSec: toNumber(e?.detectedAgoSec)
      }));
      emit("geofenceEvents", events.reverse());
    }, onError(`${base}/geofence_events`));
    activeRefs.push(zoneEvents);
  },

  detachDeviceListeners() {
    activeRefs.forEach((ref) => ref.off());
    activeRefs = [];
  },

  attachParentListener(db, user) {
    const parentPath = APP_CONFIG.backend?.parentLocationPath;
    if (!parentPath) return;
    parentLocationRef = db.ref(`${parentPath}/${user.uid}/location`);
    parentLocationRef.on("value", (snapshot) => {
      const data = snapshot.val();
      const lat = toNumber(data?.lat);
      const lng = toNumber(data?.lng);
      if (lat != null && lng != null) emit("parentLocation", { lat, lng });
    }, (error) => console.warn("Guardian location listener cancelled:", error));
  },

  detachParentListener() {
    if (parentLocationRef) {
      parentLocationRef.off();
      parentLocationRef = null;
    }
  },

  // -------------------------------------------------------
  // REST fallback (SDK failed to load)
  // -------------------------------------------------------

  initRestPolling(baseUrl) {
    const base = `${baseUrl}/devices/${deviceId()}`;
    const get = async (url) => {
      const res = await fetch(url);
      if (!res.ok) {
        throw Object.assign(new Error(`HTTP ${res.status}`), {
          code: res.status === 401 || res.status === 403 ? "PERMISSION_DENIED" : undefined
        });
      }
      return res.json();
    };

    const pollLive = async () => {
      try {
        const [live, sos, zones, zoneAlert] = await Promise.all([
          get(`${base}/live.json`),
          get(`${base}/sos_alert.json`),
          get(`${base}/geofences.json`),
          get(`${base}/geofence_alert.json`)
        ]);
        this.processTelemetry(live);
        this.processSosSnapshot(sos);
        emit("geofences", zoneList(zones));
        this.processGeofenceAlert(zoneAlert);
        setConnection("live", "Connected (REST polling)");
      } catch (error) {
        setConnection("denied", friendlyError(error, `devices/${deviceId()}`));
      }
    };

    const pollHistory = async () => {
      try {
        const start = JSON.stringify(pushKeyForTime(serverNow() - trailMs()));
        this.processHistory(await get(`${base}/history.json?orderBy="$key"&startAt=${encodeURIComponent(start)}`));
      } catch {
        // Reported by pollLive.
      }
    };

    pollLive();
    pollHistory();
    pollTimers.push(setInterval(pollLive, 5000), setInterval(pollHistory, 15000));
  },

  // -------------------------------------------------------
  // Data processing (shared by SDK and REST)
  // -------------------------------------------------------

  processTelemetry(data) {
    if (!data) {
      liveState = baseState();
      refreshFreshness();
      publishTelemetry();
      return;
    }

    const lat = toNumber(data.lat);
    const lng = toNumber(data.lng);
    const hasLocation = validCoordinates(lat, lng);
    const gpsFix = toBool(data.gpsFix);
    const diag = data.diag && typeof data.diag === "object" ? { ...data.diag } : null;

    liveState = {
      ...baseState(),
      lat: hasLocation ? lat : null,
      lng: hasLocation ? lng : null,
      hasLocation,
      // Firmware before 1.1 only sent coordinates with a fresh fix.
      gpsFix: gpsFix ?? hasLocation,
      gpsEnabled: toBool(data.gpsEnabled),
      fixAgeSec: toNumber(data.fixAgeSec),
      speed: toNumber(data.speed),
      course: toNumber(data.course),
      satellites: toNumber(data.satellites),
      satsInView: toNumber(data.satsInView),
      fixType: toText(data.fixType),
      accuracyM: toNumber(data.accuracyM),
      source: toText(data.source),
      moving: toBool(data.moving),
      wifi: normalizeWifi(data.wifi),
      wifiFix: normalizeWifiFix(data.wifiFix),
      gnss: normalizeGnss(data.gnss),
      hdop: toNumber(data.hdop),
      battery: toNumber(data.battery),
      batteryMv: toNumber(data.batteryMv),
      charging: toBool(data.charging),
      noBattery: data.noBattery === true,
      batteryLow: data.batteryLow === true,
      signal: toText(data.signal),
      gsmCsq: toNumber(data.gsmCsq),
      simReady: toBool(data.simReady),
      simStatus: toText(data.simStatus),
      gsmRegistered: toBool(data.gsmRegistered),
      modemOk: toBool(data.modemOk),
      network: toText(data.network),
      wifiRssi: toNumber(data.wifiRssi),
      fw: toText(data.fw),
      uptimeSec: toNumber(data.uptimeSec),
      heartbeatSec: toNumber(data.heartbeatSec),
      diag,
      sosActive: data.sosActive === true,
      geofence: normalizeGeofenceState(data.geofence),
      raw: data,
      timestamp: normalizeTimestamp(data.timestamp),
      status: "Offline"
    };
    liveState.status = computeStatus(liveState);

    publishTelemetry();
    refreshFreshness();
  },

  // All points of [startMs, endMs) for the day view, oldest first. Resolves
  // to [] when nothing was recorded; rejects on a read error.
  async loadHistoryRange(startMs, endMs) {
    const startKey = pushKeyForTime(startMs);
    const endKey = pushKeyForTime(endMs); // shorter than any 20-char key with this prefix
    let data;
    if (window.firebase && firebase.apps?.length > 0) {
      const snap = await firebase.database()
        .ref(`devices/${deviceId()}/history`)
        .orderByKey().startAt(startKey).endAt(endKey)
        .once("value");
      data = snap.val();
    } else {
      const dbUrl = (APP_CONFIG.backend?.firebase?.databaseURL || "").replace(/\/+$/, "");
      const q = `orderBy=${encodeURIComponent('"$key"')}&startAt=${encodeURIComponent(JSON.stringify(startKey))}&endAt=${encodeURIComponent(JSON.stringify(endKey))}`;
      const res = await fetch(`${dbUrl}/devices/${deviceId()}/history.json?${q}`);
      if (!res.ok) throw new Error(`HTTP ${res.status}`);
      data = await res.json();
    }
    const points = Object.entries(data || {})
      .map(([key, value]) => normalizePoint(key, value))
      .filter((p) => p && (p.timestamp == null || (p.timestamp >= startMs && p.timestamp < endMs)));
    return sortPoints(points);
  },

  // Whole-window replacement (REST polling and tests).
  processHistory(data) {
    const entries = Array.isArray(data)
      ? data.map((point, index) => [String(index), point])
      : Object.entries(data || {});
    historyByKey = new Map();
    entries.forEach(([key, value]) => {
      const point = normalizePoint(key, value);
      if (point) historyByKey.set(key, point);
    });
    emit("history", historyList());
  },

  processSosSnapshot(data) {
    if (data?.active === true) {
      this.processSOS(data);
    } else if (sosIsActive) {
      // Acknowledged here or in another session.
      sosIsActive = false;
      emit("sosCleared", null);
    }
  },

  processSOS(sosData) {
    sosIsActive = true;
    const lat = toNumber(sosData.lat);
    const lng = toNumber(sosData.lng);
    const hasLocation = validCoordinates(lat, lng);
    emit("sos", {
      active: true,
      eventId: sosData.eventId || null,
      deviceName: sosData.deviceName || APP_CONFIG.device.name,
      timestamp: normalizeTimestamp(sosData.timestamp) || Date.now(),
      stage: sosData.stage || null,
      locationSource: hasLocation ? (sosData.locationSource || "current") : "none",
      smsSent: toBool(sosData.smsSent),
      callStarted: toBool(sosData.callStarted),
      callState: toText(sosData.callState),
      callAnswered: toBool(sosData.callAnswered),
      callGuardian: toNumber(sosData.callGuardian),
      callDurationSec: toNumber(sosData.callDurationSec),
      lat: hasLocation ? lat : null,
      lng: hasLocation ? lng : null,
      raw: sosData
    });
  },

  processGeofenceAlert(data) {
    if (data?.active === true) {
      geofenceAlertActive = true;
      const lat = toNumber(data.lat);
      const lng = toNumber(data.lng);
      const hasLocation = validCoordinates(lat, lng);
      emit("geofenceAlert", {
        eventId: data.eventId || null,
        source: "device",
        deviceName: data.deviceName || APP_CONFIG.device.name,
        zone: toText(data.zone) || "Safe zone",
        distanceM: toNumber(data.distanceM),
        timestamp: normalizeTimestamp(data.timestamp) || Date.now(),
        detectedAgoSec: toNumber(data.detectedAgoSec),
        returned: data.returned === true,
        returnedAt: normalizeTimestamp(data.returnedAt),
        lat: hasLocation ? lat : null,
        lng: hasLocation ? lng : null,
        raw: data
      });
    } else if (geofenceAlertActive) {
      geofenceAlertActive = false;
      emit("geofenceAlertCleared", null);
    }
  },

  // -------------------------------------------------------
  // Guardian actions
  // -------------------------------------------------------

  async publishParentLocation(lat, lng) {
    if (!window.firebase || !firebase.apps?.length || !APP_CONFIG.backend?.firebase?.apiKey) return false;
    const user = firebase.auth().currentUser;
    const path = APP_CONFIG.backend?.parentLocationPath;
    if (!user || !path) return false;
    try {
      await firebase.database().ref(`${path}/${user.uid}/location`).set({
        lat,
        lng,
        updatedAt: firebase.database.ServerValue.TIMESTAMP,
        uid: user.uid
      });
      return true;
    } catch (error) {
      console.error("Could not publish guardian location:", error);
      return false;
    }
  },

  // Returns true when the acknowledgement reached the database.
  async acknowledgeSOS() {
    const path = `devices/${deviceId()}/sos_alert`;
    try {
      if (window.firebase && firebase.apps?.length > 0) {
        await firebase.database().ref(path).update({
          active: false,
          acknowledgedAt: firebase.database.ServerValue.TIMESTAMP
        });
      } else {
        const dbUrl = (APP_CONFIG.backend?.firebase?.databaseURL || "").replace(/\/+$/, "");
        const response = await fetch(`${dbUrl}/${path}.json`, {
          method: "PATCH",
          headers: { "Content-Type": "application/json" },
          body: JSON.stringify({ active: false, acknowledgedAt: { ".sv": "timestamp" } })
        });
        if (!response.ok) throw new Error(`Firebase responded ${response.status}`);
      }
      sosIsActive = false;
      return true;
    } catch (err) {
      console.error("Failed to acknowledge SOS:", err);
      return false;
    }
  },

  // Creates a zone (no id) or updates one. Returns true when saved. The
  // device reads name/lat/lng/radiusM/enabled (see docs/ARCHITECTURE.md).
  async saveGeofence({ id, name, type = "circle", lat, lng, radiusM, points, enabled = true }) {
    if (!window.firebase || !firebase.apps?.length) return false;
    const base = firebase.database().ref(`devices/${deviceId()}/geofences`);
    const round = (v) => Number(v.toFixed(6));
    const polygon = type === "polygon";
    const center = polygon ? centroid(points) : { lat, lng };
    // null removes the other shape's fields when a zone changes shape.
    const zone = {
      name: String(name || "Safe zone").slice(0, 24),
      type: polygon ? "polygon" : "circle",
      lat: round(center.lat),
      lng: round(center.lng),
      radiusM: polygon ? null : Math.round(radiusM),
      points: polygon ? points.flatMap(([pLat, pLng]) => [round(pLat), round(pLng)]) : null,
      enabled: Boolean(enabled),
      updatedAt: firebase.database.ServerValue.TIMESTAMP
    };
    try {
      if (id) {
        await base.child(id).update(zone);
      } else {
        await base.push({ ...zone, createdAt: firebase.database.ServerValue.TIMESTAMP });
      }
      return true;
    } catch (error) {
      console.error("Could not save safe zone:", error);
      return false;
    }
  },

  // One surveyed reference point (a place may have several).
  async savePlace({ name, lat, lng, radiusM = 15, samples, apsText }) {
    if (!window.firebase || !firebase.apps?.length) return false;
    try {
      await firebase.database().ref(`devices/${deviceId()}/places`).push({
        name: String(name || "Place").slice(0, 23),
        lat: Number(lat.toFixed(6)),
        lng: Number(lng.toFixed(6)),
        radiusM: Math.round(radiusM),
        samples,
        aps: apsText,
        createdAt: firebase.database.ServerValue.TIMESTAMP
      });
      return true;
    } catch (error) {
      console.error("Could not save the place:", error);
      return false;
    }
  },

  // Shared device settings (devices/<id>/settings), e.g. historyDays.
  async loadSettings() {
    if (!window.firebase || !firebase.apps?.length) return {};
    try {
      const snap = await firebase.database().ref(`devices/${deviceId()}/settings`).once("value");
      return snap.val() || {};
    } catch (error) {
      console.warn("Could not read settings:", error);
      return {};
    }
  },

  async saveSettings(values) {
    if (!window.firebase || !firebase.apps?.length) return false;
    try {
      await firebase.database().ref(`devices/${deviceId()}/settings`).update(values);
      return true;
    } catch (error) {
      console.error("Could not save settings:", error);
      return false;
    }
  },

  // Deletes history points older than beforeMs (all when beforeMs is
  // Infinity), 400 keys per write so large histories do not time out.
  // Returns the number deleted, or -1 on error.
  async purgeHistory(beforeMs) {
    if (!window.firebase || !firebase.apps?.length) return -1;
    const ref = firebase.database().ref(`devices/${deviceId()}/history`);
    let deleted = 0;
    try {
      for (let round = 0; round < 50; round++) {
        let query = ref.orderByKey().limitToFirst(400);
        if (Number.isFinite(beforeMs)) query = query.endAt(pushKeyForTime(beforeMs));
        const snap = await query.once("value");
        const keys = Object.keys(snap.val() || {});
        if (!keys.length) break;
        await ref.update(Object.fromEntries(keys.map((k) => [k, null])));
        deleted += keys.length;
        if (keys.length < 400) break;
      }
      return deleted;
    } catch (error) {
      console.error("Could not delete history:", error);
      return -1;
    }
  },

  async deletePlace(id) {
    if (!window.firebase || !firebase.apps?.length || !id) return false;
    try {
      await firebase.database().ref(`devices/${deviceId()}/places/${id}`).remove();
      return true;
    } catch (error) {
      console.error("Could not delete the place:", error);
      return false;
    }
  },

  async setGeofenceEnabled(id, enabled) {
    if (!window.firebase || !firebase.apps?.length || !id) return false;
    try {
      await firebase.database().ref(`devices/${deviceId()}/geofences/${id}`).update({
        enabled: Boolean(enabled),
        updatedAt: firebase.database.ServerValue.TIMESTAMP
      });
      return true;
    } catch (error) {
      console.error("Could not update safe zone:", error);
      return false;
    }
  },

  async deleteGeofence(id) {
    if (!window.firebase || !firebase.apps?.length || !id) return false;
    try {
      await firebase.database().ref(`devices/${deviceId()}/geofences/${id}`).remove();
      return true;
    } catch (error) {
      console.error("Could not delete safe zone:", error);
      return false;
    }
  },

  async acknowledgeGeofenceAlert() {
    if (!window.firebase || !firebase.apps?.length) return false;
    try {
      await firebase.database().ref(`devices/${deviceId()}/geofence_alert`).update({
        active: false,
        acknowledgedAt: firebase.database.ServerValue.TIMESTAMP
      });
      geofenceAlertActive = false;
      return true;
    } catch (error) {
      console.error("Could not acknowledge safe-zone alert:", error);
      return false;
    }
  },

  stop() {
    this.detachDeviceListeners();
    this.detachParentListener();
    pollTimers.forEach(clearInterval);
    pollTimers = [];
    clearInterval(historyPruneTimer);
    freshnessTimers.forEach(clearTimeout);
    freshnessTimers = [];
  }
};
