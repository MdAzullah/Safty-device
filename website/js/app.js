/* =========================================================
   GUARDIAN BEACON — Application Entrypoint
   ========================================================= */

import { APP_CONFIG } from "./config.js";
import { demoDataService } from "./demoData.js";
import { geocodeService } from "./services/geocodeService.js";
import { liveDataService } from "./services/liveDataService.js";
import { FP, createScanBuffer, matchScan } from "./services/wifiLocator.js";
import { createLocationEngine } from "./services/locationEngine.js";
import { GeofenceController } from "./modules/geofenceController.js";
import { MapController } from "./modules/mapController.js";
import { PlacesController } from "./modules/placesController.js";
import { SidebarController } from "./modules/sidebarController.js";
import { SosController } from "./modules/sosController.js";

const $ = (id) => document.getElementById(id);
const STORAGE_THEME_KEY = "guardian_beacon_theme";
const STORAGE_DEV_KEY = "guardian_beacon_dev_mode";
// A new place name is looked up after the device moves this far.
const PLACE_REFRESH_DISTANCE_M = 40;

let mapController;
let sidebarController;
let sosController;
let geofenceController;
let placesController;
let places = [];
const locationEngine = createLocationEngine();
const scanBuffer = createScanBuffer();
let activeDataService;
let latestTelemetry = {};
// Demo mode has no Firebase feed; treat it as always connected.
let latestConnection = { state: "live", message: "" };
let sosActive = false;
let previousStatus = null;
let batteryWasLow = false;
let placePoint = null;
// What the map trail shows: the live last 24 h, or one chosen day.
let historyView = { mode: "live" };
let livePoints = [];
let historyRequest = 0;

const now = () => activeDataService?.serverNow?.() ?? Date.now();

function initDashboard() {
  window.__appStarted = true; // see the start-up check in index.html
  sidebarController = new SidebarController();
  sosController = new SosController();

  try {
    mapController = new MapController("map");
  } catch (error) {
    console.error(error);
    mapController = null;
  }

  initTheme();
  initAuthUi();
  bindEventHandlers();
  initNotifications();
  initHistoryControls();

  activeDataService = APP_CONFIG.USE_LIVE_DATA ? liveDataService : demoDataService;

  initSettings();

  geofenceController = new GeofenceController({
    map: mapController,
    service: activeDataService,
    live: APP_CONFIG.USE_LIVE_DATA,
    toast: showToast,
    notify,
    chime: (frequency) => sosController.chime(frequency)
  });

  placesController = new PlacesController({ map: mapController, service: activeDataService, toast: showToast });

  activeDataService.onTelemetry((raw) => {
    const telemetry = withWifiMatch(raw);
    latestTelemetry = telemetry;
    updateDeviceMarker();
    sidebarController.updateStatus(telemetry);
    sidebarController.updateLastSeen(telemetry.timestamp, now());
    refreshFeedStatus();
    updatePlace(telemetry);
    geofenceController.updateTelemetry(telemetry);
    placesController.updateTelemetry(telemetry);
    announceOnline(telemetry.status);
    announceLowBattery(telemetry);
  });

  activeDataService.onPlaces?.((list) => {
    places = list;
    placesController.setPlaces(list);
    if (latestTelemetry.timestamp) {
      latestTelemetry = withWifiMatch(latestTelemetry);
      updateDeviceMarker();
      sidebarController.updateStatus(latestTelemetry);
      placesController.updateTelemetry(latestTelemetry);
    }
  });

  activeDataService.onGeofences?.((zones) => geofenceController.setZones(zones));
  activeDataService.onGeofenceAlert?.((alert) => geofenceController.showAlert(alert));
  activeDataService.onGeofenceAlertCleared?.(() => geofenceController.hideAlert());
  activeDataService.onGeofenceEvents?.((events) => geofenceController.setEvents(events));

  activeDataService.onConnection?.((connection) => {
    latestConnection = connection;
    refreshFeedStatus();
    if (connection.state === "live" && APP_CONFIG.USE_LIVE_DATA) applyRetention();
  });

  activeDataService.onHistory((points) => {
    livePoints = points;
    if (historyView.mode === "live") {
      mapController?.setHistory(points);
      sidebarController.renderHistoryList(points);
    } else {
      mergeLiveIntoDay(points);
    }
  });

  activeDataService.onParentLocation?.((location) => {
    if (mapController?.setParentLocation(location.lat, location.lng)) {
      showMapMessage("Your saved location is shown on the map");
    }
  });

  activeDataService.onSOS((sosEvent) => {
    sosActive = true;
    const isNew = sosController.show(sosEvent);
    if (sosEvent.lat != null && sosEvent.lng != null) {
      mapController?.setLive(sosEvent.lat, sosEvent.lng, { pan: isNew, state: "sos" });
      geocodeService.placeName(sosEvent.lat, sosEvent.lng).then((name) => sosController.setPlace(name));
    }
    if (isNew) {
      notify(`SOS from ${sosEvent.deviceName || APP_CONFIG.device.name}`, "The device is contacting guardians. Open the dashboard.", "sos");
    }
  });

  activeDataService.onSOSCleared?.(() => {
    sosActive = false;
    sosController.hide();
    updateDeviceMarker();
  });

  if (APP_CONFIG.USE_LIVE_DATA) {
    liveDataService.start();
  } else {
    demoDataService.startSimulation();
  }

  // "Last seen" text; one text node per second.
  setInterval(() => sidebarController.updateLastSeen(latestTelemetry.timestamp, now()), 1000);
}

// Indoor position from nearby Wi-Fi: the device's own match when it has
// one, otherwise matched here against the recorded places. Only a fresh
// scan counts.
function withWifiMatch(t) {
  let wifiMatch = t.wifiFix || null;
  const merged = scanBuffer.add(t.wifi, now());
  if (!wifiMatch && merged.length && places.length &&
      (t.wifi.scanAgeSec == null || t.wifi.scanAgeSec <= FP.maxScanAgeSec)) {
    wifiMatch = matchScan(merged, places).match;
  }
  const withMatch = { ...t, wifiMatch };
  // One best position (GPS, Wi-Fi place or last known) for the whole page.
  return { ...withMatch, best: locationEngine.update(withMatch) };
}

// Place name for the live location; looked up again only after real
// movement (the geocoder also caches and rate-limits).
function updatePlace(t) {
  // Indoors a Wi-Fi place match names the place directly.
  if (t.best?.source === "wifi" && t.status === "Online") {
    placePoint = null;
    const b = t.best;
    sidebarController.setPlace(`${b.exact ? "At" : "Near"} ${b.place} · Wi-Fi, ±${b.accuracyM} m`, "name");
    mapController?.setLivePlace(null);
    return;
  }
  if (!t.hasLocation || t.lat == null || t.lng == null) {
    placePoint = null;
    sidebarController.setPlace(null, "none");
    mapController?.setLivePlace(null);
    return;
  }
  if (placePoint && geocodeService.distanceM(placePoint.lat, placePoint.lng, t.lat, t.lng) < PLACE_REFRESH_DISTANCE_M) {
    return;
  }
  const point = { lat: t.lat, lng: t.lng };
  const firstLookup = !placePoint;
  placePoint = point;
  if (firstLookup) sidebarController.setPlace(null, "loading");

  geocodeService.placeName(point.lat, point.lng).then((name) => {
    if (placePoint !== point) return; // a newer position is being resolved
    const prefix = t.gpsFix === false ? "Last seen near" : "Near";
    sidebarController.setPlace(name ? `${prefix} ${name}` : null, name ? "name" : "none");
    mapController?.setLivePlace(name);
  });
}

// "Back online" after the device was Delayed/Offline (not on first load).
function announceOnline(status) {
  if (status === previousStatus) return;
  if (status === "Online" && (previousStatus === "Offline" || previousStatus === "Stale")) {
    showToast("Device is back online");
    if (previousStatus === "Offline") notify(`${latestTelemetry.name || "Device"} is online`, "Live updates have resumed.", "online");
  }
  previousStatus = status;
}

// Once per low-battery episode (the device beeps its own reminders).
function announceLowBattery(t) {
  const low = t.batteryLow === true && t.charging !== true;
  if (low && !batteryWasLow) {
    const level = t.battery != null ? ` (${t.battery}%)` : "";
    showToast(`Battery low${level}. Charge the device soon.`);
    notify(`${t.name || "Device"} battery low${level}`, "Charge the device soon.", "battery");
  }
  batteryWasLow = low;
}

function updateDeviceMarker() {
  if (!mapController) return;
  const t = latestTelemetry;
  if (t.lat == null || t.lng == null) {
    if (!t.timestamp) mapController.clearLive();
    return;
  }
  // The location engine's choice: a Wi-Fi place is shown as an estimate.
  const b = t.best;
  if (b && !sosActive && t.status === "Online" && b.source === "wifi") {
    mapController.setWifiLabel(`${b.exact ? "at" : "near"} ${b.place} (Wi-Fi)`);
    mapController.setLive(b.lat, b.lng, { state: "wifi", accuracyM: b.accuracyM });
    return;
  }
  const state = sosActive ? "sos" : t.status === "Online" && t.gpsFix !== false ? "live" : "stale";
  mapController.setLive(t.lat, t.lng, { state, accuracyM: t.accuracyM });
}

// ---------------------------------------------------------
// Status chip + panel notice
// ---------------------------------------------------------

function refreshFeedStatus() {
  const feed = latestConnection.state;
  const t = latestTelemetry;

  let chip = ["connecting", "Connecting"];
  let notice = null;
  let tone = "info";

  if (feed === "signed-out") {
    chip = ["neutral", "Signed out"];
  } else if (feed === "denied" || feed === "error") {
    chip = ["error", "No access"];
    notice = latestConnection.message;
    tone = "error";
  } else if (feed === "connecting") {
    notice = latestConnection.message;
  } else if (t.status === "Online") {
    chip = ["online", "Live"];
    if (t.gpsFix === false && t.best?.source === "wifi") {
      notice = `GPS cannot see the sky. Position estimated from nearby Wi-Fi: ${t.best.exact ? "at" : "near"} ${t.best.place}.`;
    } else if (t.gpsFix === false) {
      notice = t.hasLocation
        ? "GPS is searching for satellites. The map shows the last known location."
        : "GPS is searching for satellites. Location appears once the device has a fix (needs open sky).";
    }
  } else if (t.status === "Stale") {
    chip = ["stale", "Delayed"];
    notice = "Updates from the device are delayed. Waiting for the next one…";
    tone = "warn";
  } else if (t.status === "Waiting") {
    notice = latestConnection.message || "Waiting for the first update from the device…";
  } else {
    chip = ["offline", "Offline"];
    notice = "The device is not sending updates. Check its power and Wi-Fi connection.";
    tone = "error";
  }

  const pill = $("connPill");
  if (pill) {
    pill.dataset.state = chip[0];
    $("connText").textContent = chip[1];
  }
  sidebarController.setNotice(notice, tone);
}

// ---------------------------------------------------------
// Authentication UI
// ---------------------------------------------------------

function initAuthUi() {
  const overlay = $("signinOverlay");

  if (!APP_CONFIG.USE_LIVE_DATA) {
    $("accountArea").hidden = true;
    overlay.hidden = true;
    return;
  }

  const config = APP_CONFIG.backend?.firebase;
  if (!window.firebase || !config?.apiKey) {
    overlay.hidden = false;
    setAuthError("The sign-in service could not load. Check your internet connection and refresh.");
    return;
  }

  if (!firebase.apps.length) firebase.initializeApp(config);

  firebase.auth().onAuthStateChanged((user) => {
    $("btnOpenSignIn").hidden = Boolean(user);
    $("accountSigned").hidden = !user;
    $("accountEmail").textContent = user?.email || "";
    overlay.hidden = Boolean(user);
    if (!user) {
      setAuthError("");
      $("guardianEmail")?.focus({ preventScroll: true });
    }
  });
}

function setAuthError(message, invalid = false) {
  const status = $("guardianAuthStatus");
  if (status) status.textContent = message;
  ["guardianEmail", "guardianPassword"].forEach((id) => {
    $(id)?.setAttribute("aria-invalid", invalid ? "true" : "false");
  });
}

async function signIn(event) {
  event?.preventDefault();
  const email = $("guardianEmail").value.trim();
  const password = $("guardianPassword").value;
  const button = $("guardianSignIn");

  if (!email || !password) {
    setAuthError("Enter your email and password.", true);
    return;
  }
  if (!window.firebase?.apps?.length) {
    setAuthError("The sign-in service could not load. Check your internet connection and refresh.");
    return;
  }

  button.disabled = true;
  button.textContent = "Signing in…";
  setAuthError("");
  try {
    await firebase.auth().signInWithEmailAndPassword(email, password);
    $("guardianPassword").value = "";
  } catch (error) {
    console.error("Guardian sign-in failed:", error.code, error.message);
    setAuthError(describeAuthError(error), true);
  } finally {
    button.disabled = false;
    button.textContent = "Sign in";
  }
}

// Firebase hides whether an email exists (email enumeration protection), so
// a missing account and a wrong password produce the same error.
function describeAuthError(error) {
  switch (error?.code) {
    case "auth/invalid-credential":
    case "auth/invalid-login-credentials":
    case "auth/wrong-password":
    case "auth/user-not-found":
      return "Email or password is incorrect.";
    case "auth/invalid-email":
      return "That email address is not valid.";
    case "auth/user-disabled":
      return "This account has been disabled.";
    case "auth/too-many-requests":
      return "Too many attempts. Wait a few minutes and try again.";
    case "auth/operation-not-allowed":
      return "Email sign-in is disabled for this project (Firebase Authentication → Sign-in method).";
    case "auth/network-request-failed":
      return "Network error. Check your internet connection.";
    case "auth/api-key-not-valid.-please-pass-a-valid-api-key.":
    case "auth/invalid-api-key":
      return "The Firebase API key is invalid. Check apiKey in js/config.js.";
    default:
      return `Sign-in failed (${error?.code || error?.message || "unknown error"}).`;
  }
}

// ---------------------------------------------------------
// Actions
// ---------------------------------------------------------

function bindEventHandlers() {
  const centerOnDevice = () => {
    if (!mapController?.centerOnLive()) showToast("No device location received yet");
  };
  $("btnCenter").addEventListener("click", centerOnDevice);
  $("btnCenterMapTop").addEventListener("click", centerOnDevice);
  $("sosLocate").addEventListener("click", centerOnDevice);

  $("signinForm").addEventListener("submit", signIn);
  $("btnOpenSignIn").addEventListener("click", () => {
    $("signinOverlay").hidden = false;
    $("guardianEmail").focus();
  });
  $("guardianSignOut").addEventListener("click", async () => {
    try {
      await firebase.auth().signOut();
    } catch (error) {
      showToast(error.message);
    }
  });

  $("btnParentLocation").addEventListener("click", locateGuardian);

  $("btnCopyCoords").addEventListener("click", async () => {
    const { lat, lng } = activeDataService.getDeviceState();
    if (lat == null) return;
    try {
      await navigator.clipboard.writeText(`${lat.toFixed(6)}, ${lng.toFixed(6)}`);
      showToast("Coordinates copied");
    } catch {
      showToast("Copy is not available in this browser");
    }
  });

  const callBtn = $("btnCall");
  if (!APP_CONFIG.device.phone) {
    callBtn.disabled = true;
    callBtn.title = "Add the device phone number in js/config.local.js";
  }
  callBtn.addEventListener("click", () => {
    const phone = APP_CONFIG.device.phone;
    if (phone) window.location.href = `tel:${phone.replace(/\s+/g, "")}`;
  });

  $("btnShare").addEventListener("click", shareLocation);

  // Recent locations: click (or Enter) a row to show its place name.
  const showHistoryPlace = (row) => {
    if (!row?.dataset.key) return;
    mapController?.highlightPoint(Number(row.dataset.lat), Number(row.dataset.lng));
    sidebarController.setHistoryPlace(row.dataset.key, "Looking up place…");
    geocodeService.placeName(row.dataset.lat, row.dataset.lng)
      .then((name) => sidebarController.setHistoryPlace(row.dataset.key, name));
  };
  $("historyList").addEventListener("click", (event) => showHistoryPlace(event.target.closest("li")));
  $("historyList").addEventListener("keydown", (event) => {
    if (event.key === "Enter") showHistoryPlace(event.target.closest("li"));
  });

  $("sosAck").addEventListener("click", async () => {
    if (!APP_CONFIG.USE_LIVE_DATA) {
      sosActive = false;
      sosController.hide();
      updateDeviceMarker();
      return;
    }
    const button = $("sosAck");
    button.disabled = true;
    const ok = await liveDataService.acknowledgeSOS();
    button.disabled = false;
    if (ok) {
      sosActive = false;
      sosController.hide();
      updateDeviceMarker();
      showToast("SOS acknowledged");
    } else {
      showToast("Could not acknowledge the SOS. Check your connection and sign-in.");
    }
  });

  // Browser-only preview of the alert UI; does not contact the device.
  $("btnTestSos").addEventListener("click", () => {
    const state = activeDataService.getDeviceState();
    if (APP_CONFIG.USE_LIVE_DATA) {
      liveDataService.processSOS({
        active: true,
        eventId: `test-${Date.now()}`,
        deviceName: `${APP_CONFIG.device.name} (test)`,
        stage: "triggered",
        timestamp: Date.now(),
        lat: state.lat,
        lng: state.lng
      });
    } else {
      demoDataService.triggerSimulatedSOS();
    }
  });
}

function locateGuardian() {
  if (!navigator.geolocation) {
    showMapMessage("This browser cannot share its location");
    return;
  }
  showMapMessage("Waiting for location permission…", 0);
  navigator.geolocation.getCurrentPosition(
    ({ coords }) => {
      if (!mapController?.setParentLocation(coords.latitude, coords.longitude)) {
        showMapMessage("The browser returned an invalid location");
        return;
      }
      mapController.fitChildAndParent();
      showMapMessage("Your location is shown on the map");
      if (APP_CONFIG.USE_LIVE_DATA) {
        liveDataService.publishParentLocation(coords.latitude, coords.longitude).then((saved) => {
          if (saved) showMapMessage("Your location is saved to your account");
        });
      }
    },
    (error) => {
      showMapMessage(error.code === error.PERMISSION_DENIED
        ? "Location permission was denied"
        : error.code === error.TIMEOUT
          ? "Location request timed out. Try again."
          : "Your location is unavailable");
    },
    { enableHighAccuracy: true, timeout: 15000, maximumAge: 10000 }
  );
}

async function shareLocation() {
  const state = activeDataService.getDeviceState();
  if (state.lat == null || state.lng == null) {
    showToast("No device location to share yet");
    return;
  }
  const url = `https://www.google.com/maps?q=${state.lat},${state.lng}`;
  const text = `${state.name} location (${new Date(state.timestamp || Date.now()).toLocaleTimeString()}): ${url}`;

  if (navigator.share) {
    try {
      await navigator.share({ title: `${state.name} location`, text, url });
    } catch {
      // Share sheet dismissed
    }
    return;
  }
  try {
    await navigator.clipboard.writeText(text);
    showToast("Location link copied");
  } catch {
    showToast("Sharing is not available in this browser");
  }
}

// ---------------------------------------------------------
// Theme
// ---------------------------------------------------------

function storedTheme() {
  try {
    return localStorage.getItem(STORAGE_THEME_KEY);
  } catch {
    return null;
  }
}

function initTheme() {
  // The inline script in <head> already applied the theme before paint.
  let theme = document.documentElement.getAttribute("data-theme");
  if (!storedTheme() && APP_CONFIG.map.defaultTheme && APP_CONFIG.map.defaultTheme !== "system") {
    theme = APP_CONFIG.map.defaultTheme;
  }
  applyTheme(theme || "light");

  $("themeToggleBtn").addEventListener("click", () => {
    const next = document.documentElement.getAttribute("data-theme") === "dark" ? "light" : "dark";
    applyTheme(next);
    try {
      localStorage.setItem(STORAGE_THEME_KEY, next);
    } catch {
      // Private mode: theme applies for this visit only.
    }
  });

  window.matchMedia("(prefers-color-scheme: dark)").addEventListener("change", (event) => {
    if (!storedTheme()) applyTheme(event.matches ? "dark" : "light");
  });
}

function applyTheme(theme) {
  document.documentElement.setAttribute("data-theme", theme);
  const dark = theme === "dark";
  $("themeIcon")?.setAttribute("href", dark ? "#i-sun" : "#i-moon");
  const button = $("themeToggleBtn");
  button?.setAttribute("aria-label", dark ? "Switch to light theme" : "Switch to dark theme");
  button?.setAttribute("title", dark ? "Switch to light theme" : "Switch to dark theme");
  document.querySelector('meta[name="theme-color"]')?.setAttribute("content", dark ? "#13171d" : "#ffffff");
  mapController?.setTheme(theme);
}

// ---------------------------------------------------------
// Browser notifications (SOS, safe zone, back online)
// Shown only while the dashboard is in the background; the banner is the
// alert when it is visible. Needs the page to stay open (no push service).
// ---------------------------------------------------------

function initNotifications() {
  const button = $("btnNotify");
  if (!button || !("Notification" in window)) return;
  $("settingAlerts").hidden = false;

  const render = () => {
    const permission = Notification.permission;
    $("btnNotifyText").textContent = permission === "granted"
      ? "On"
      : permission === "denied" ? "Blocked" : "Enable";
    button.disabled = permission !== "default";
    button.title = permission === "denied" ? "Allow notifications for this site in the browser settings" : "";
  };
  render();

  button.addEventListener("click", async () => {
    try {
      await Notification.requestPermission();
    } catch {
      // Older Safari uses a callback; the permission is re-read below.
    }
    render();
    if (Notification.permission === "granted") showToast("Alerts will appear while this tab is in the background");
  });
}

// ---------------------------------------------------------
// Settings: history retention, browser alerts, developer mode
// ---------------------------------------------------------

const DEFAULT_HISTORY_DAYS = 30;
let retentionApplied = false;

// Applies the shared retention once per session (needs a signed-in guardian).
async function applyRetention() {
  if (retentionApplied) return;
  retentionApplied = true;
  const settings = await activeDataService.loadSettings();
  const days = settings.historyDays ?? DEFAULT_HISTORY_DAYS;
  $("historyDays").value = String(days);
  if (days > 0) {
    const deleted = await activeDataService.purgeHistory(now() - days * 86400000);
    if (deleted > 0) console.info(`History retention: deleted ${deleted} points older than ${days} days`);
  }
}

function initRetentionControls() {
  $("historyDays").value = String(DEFAULT_HISTORY_DAYS);
  $("historyDays").addEventListener("change", async () => {
    const days = Number($("historyDays").value);
    const ok = await activeDataService.saveSettings({ historyDays: days });
    if (!ok) {
      showToast("Could not save the setting. Check your connection and sign-in.");
      return;
    }
    if (days > 0) {
      const deleted = await activeDataService.purgeHistory(now() - days * 86400000);
      showToast(deleted > 0 ? `Saved. Deleted ${deleted} older points.` : "Saved.");
    } else {
      showToast("Saved. History is kept until you delete it.");
    }
  });
  $("btnPurgeHistory").addEventListener("click", async () => {
    if (!window.confirm("Delete ALL stored location history? This cannot be undone.")) return;
    const button = $("btnPurgeHistory");
    button.disabled = true;
    const deleted = await activeDataService.purgeHistory(Infinity);
    button.disabled = false;
    showToast(deleted >= 0 ? `Deleted ${deleted} history points.` : "Could not delete the history. Check your connection and sign-in.");
  });
}

function initSettings() {
  initRetentionControls();
  const dialog = $("settingsDialog");
  $("btnSettings")?.addEventListener("click", () => {
    if (typeof dialog.showModal === "function") dialog.showModal();
    else dialog.setAttribute("open", "");
  });
  // Close when clicking the backdrop.
  dialog?.addEventListener("click", (event) => {
    if (event.target === dialog) dialog.close();
  });

  const toggle = $("devModeToggle");
  if (!APP_CONFIG.features?.developerMode) {
    $("settingDev").hidden = true; // production build: no developer mode
    return;
  }

  // The developer page keeps demo mode when the dashboard runs in it.
  const devHref = APP_CONFIG.USE_LIVE_DATA ? "developer.html" : "developer.html?demo";
  $("btnDevPage").href = devHref;
  $("devPageLink").href = devHref;

  const apply = (on) => {
    $("btnDevPage").hidden = !on;
    $("devPageLink").hidden = !on;
  };

  let enabled = false;
  try {
    enabled = localStorage.getItem(STORAGE_DEV_KEY) === "1";
  } catch {
    // Storage unavailable: developer mode starts off.
  }
  toggle.checked = enabled;
  apply(enabled);

  toggle.addEventListener("change", () => {
    apply(toggle.checked);
    try {
      localStorage.setItem(STORAGE_DEV_KEY, toggle.checked ? "1" : "0");
    } catch {
      // Private mode: applies for this visit only.
    }
    if (toggle.checked) showToast("Developer mode on: open the developer page from the </> icon");
  });
}

function notify(title, body, tag) {
  if (!("Notification" in window) || Notification.permission !== "granted") return;
  if (document.visibilityState === "visible" && document.hasFocus()) return;
  try {
    new Notification(title, { body, tag, renotify: true, requireInteraction: tag !== "online" });
  } catch {
    // Some mobile browsers only allow notifications from a service worker.
  }
}

// ---------------------------------------------------------
// Feedback
// ---------------------------------------------------------

let mapMessageTimer = null;

// durationMs 0 keeps the message until replaced.
// ---------------------------------------------------------
// Location history: last 24 h (live) or one day
// History keys are time-ordered, so a day is loaded by key range; the
// day boundaries are the guardian's local midnight.
// ---------------------------------------------------------

function localDateValue(date) {
  const pad = (n) => String(n).padStart(2, "0");
  return `${date.getFullYear()}-${pad(date.getMonth() + 1)}-${pad(date.getDate())}`;
}

function daysAgo(n) {
  const d = new Date();
  d.setHours(0, 0, 0, 0);
  d.setDate(d.getDate() - n);
  return d;
}

function initHistoryControls() {
  const input = $("historyDate");
  if (input) {
    input.max = localDateValue(new Date());
    input.addEventListener("change", () => {
      if (!input.value) return;
      const [y, m, d] = input.value.split("-").map(Number);
      showHistoryDay(new Date(y, m - 1, d));
    });
  }
  document.querySelectorAll(".day-chip").forEach((chip) => {
    chip.addEventListener("click", () => {
      if (chip.dataset.day === "live") showLiveHistory();
      else showHistoryDay(daysAgo(Number(chip.dataset.day)));
    });
  });
  $("historyModeBack")?.addEventListener("click", showLiveHistory);
}

function markHistorySelection(dayValue) {
  const today = localDateValue(new Date());
  const yesterday = localDateValue(daysAgo(1));
  const chipFor = dayValue == null ? "live" : dayValue === today ? "0" : dayValue === yesterday ? "1" : null;
  document.querySelectorAll(".day-chip").forEach((chip) => {
    const active = chip.dataset.day === chipFor;
    chip.classList.toggle("is-active", active);
    chip.setAttribute("aria-pressed", String(active));
  });
  const input = $("historyDate");
  if (input) {
    input.max = today;
    input.value = dayValue || "";
    input.closest(".day-picker")?.classList.toggle("is-active", Boolean(dayValue) && chipFor == null);
  }
}

function showLiveHistory() {
  historyRequest++;
  historyView = { mode: "live" };
  markHistorySelection(null);
  $("historyMode").hidden = true;
  $("legendTrail").textContent = "Path (24 h)";
  mapController?.clearHighlight();
  mapController?.setHistory(livePoints);
  sidebarController.renderHistoryList(livePoints);
  mapController?.centerOnLive();
}

async function showHistoryDay(date) {
  const start = new Date(date.getFullYear(), date.getMonth(), date.getDate()).getTime();
  const end = new Date(date.getFullYear(), date.getMonth(), date.getDate() + 1).getTime();
  if (start > Date.now()) {
    showToast("That date is in the future");
    return;
  }
  const label = date.toLocaleDateString([], {
    weekday: "short",
    day: "numeric",
    month: "short",
    ...(date.getFullYear() !== new Date().getFullYear() ? { year: "numeric" } : {})
  });
  const request = ++historyRequest;
  historyView = { mode: "day", start, end, label, points: [] };

  markHistorySelection(localDateValue(date));
  $("historyModeText").textContent = `Showing ${label}`;
  $("historyMode").hidden = false;
  $("legendTrail").textContent = `Path (${label})`;
  mapController?.clearHighlight();
  mapController?.setHistory([]);
  sidebarController.renderHistoryList([], { mode: "day", label, loading: true });

  let points = [];
  try {
    points = await activeDataService.loadHistoryRange(start, end);
  } catch (error) {
    console.error("Could not load history:", error);
    showToast("Could not load that day. Check your connection and sign-in.");
  }
  if (request !== historyRequest) return; // another day was chosen meanwhile

  historyView.points = points;
  mapController?.setHistory(points, { fit: true });
  sidebarController.renderHistoryList(points, { mode: "day", label });
  if (!points.length) showMapMessage(`No locations were recorded on ${label}`);
}

// While today is open, new live points belong to it too.
function mergeLiveIntoDay(points) {
  const view = historyView;
  if (view.mode !== "day" || !view.points || Date.now() >= view.end) return;
  const known = new Set(view.points.map((p) => p.key ?? p.timestamp));
  const fresh = points.filter((p) => p.timestamp >= view.start && p.timestamp < view.end && !known.has(p.key ?? p.timestamp));
  if (!fresh.length) return;
  view.points = [...view.points, ...fresh].sort((a, b) => a.timestamp - b.timestamp);
  mapController?.setHistory(view.points);
  sidebarController.renderHistoryList(view.points, { mode: "day", label: view.label });
}

function showMapMessage(message, durationMs = 4000) {
  const el = $("parentLocationStatus");
  if (!el) return;
  el.textContent = message;
  el.hidden = false;
  clearTimeout(mapMessageTimer);
  if (durationMs > 0) mapMessageTimer = setTimeout(() => { el.hidden = true; }, durationMs);
}

function showToast(message) {
  document.querySelector(".toast")?.remove();
  const toast = document.createElement("div");
  toast.className = "toast";
  toast.setAttribute("role", "status");
  toast.textContent = message;
  document.body.appendChild(toast);
  setTimeout(() => {
    toast.classList.add("is-leaving");
    setTimeout(() => toast.remove(), 200);
  }, 2600);
}

if (document.readyState === "loading") {
  document.addEventListener("DOMContentLoaded", initDashboard);
} else {
  initDashboard();
}
