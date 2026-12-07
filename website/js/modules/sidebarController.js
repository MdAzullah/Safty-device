/* =========================================================
   SIDEBAR CONTROLLER
   Renders the device panel: summary, location, health, location
   history (last 24 h or one day) and diagnostics. Every metric renders independently (an
   unknown value shows "—"), and the DOM is touched only when a value
   actually changes.
   ========================================================= */

import { distanceM, formatDistance } from "../services/geometry.js";

const $ = (id) => document.getElementById(id);

// Rows listed for a trail; the map shows every point.
const HISTORY_ROWS = 100;
// Jumps longer than this between two points are not counted as travel
// (device off or without a fix in between).
const MAX_TRAVEL_GAP_MS = 10 * 60 * 1000;

function formatTime(ts) {
  if (!ts) return "—";
  return new Date(ts).toLocaleTimeString([], { hour: "2-digit", minute: "2-digit", second: "2-digit" });
}

export function formatAge(ms) {
  if (ms == null) return "";
  const s = Math.max(0, Math.round(ms / 1000));
  if (s < 5) return "just now";
  if (s < 60) return `${s}s ago`;
  const m = Math.floor(s / 60);
  if (m < 60) return `${m} min ago`;
  const h = Math.floor(m / 60);
  if (h < 24) return `${h} h ago`;
  return `${Math.floor(h / 24)} d ago`;
}

function formatDuration(sec) {
  if (sec == null) return "—";
  const d = Math.floor(sec / 86400);
  const h = Math.floor((sec % 86400) / 3600);
  const m = Math.floor((sec % 3600) / 60);
  if (d > 0) return `${d}d ${h}h`;
  return h > 0 ? `${h}h ${m}m` : `${m}m ${Math.floor(sec % 60)}s`;
}

function setText(id, text) {
  const el = $(id);
  if (el && el.textContent !== text) el.textContent = text;
}

function setTone(id, tone) {
  const el = $(id);
  if (el && el.dataset.tone !== tone) el.dataset.tone = tone;
}

function wifiQuality(rssi) {
  if (rssi == null || rssi === 0) return null;
  if (rssi >= -60) return ["Excellent", "ok"];
  if (rssi >= -70) return ["Good", "ok"];
  if (rssi >= -80) return ["Fair", "warn"];
  return ["Weak", "danger"];
}

const STATUS_BADGE = {
  Online: ["Online", "ok"],
  Stale: ["Delayed", "warn"],
  Offline: ["Offline", "danger"],
  Waiting: ["Waiting", "neutral"]
};

export class SidebarController {
  constructor() {
    this.historyKey = "";
    this.diagKey = "";
    this.historyPlaces = new Map();
  }

  // Place name under the coordinates. state: "name" | "loading" | "none".
  setPlace(text, state = "name") {
    const el = $("statPlace");
    if (!el) return;
    const label = state === "loading" ? "Looking up place…" : text || "";
    setText("statPlaceText", label);
    el.hidden = state === "none" || !label;
    if (el.dataset.state !== state) el.dataset.state = state;
  }

  setHistoryPlace(key, name) {
    this.historyPlaces.set(key, name || "Place name unavailable");
    const row = $("historyList")?.querySelector(`li[data-key="${CSS.escape(key)}"]`);
    if (!row) return;
    let place = row.querySelector(".h-place");
    if (!place) {
      place = document.createElement("span");
      place.className = "h-place";
      row.appendChild(place);
    }
    place.textContent = this.historyPlaces.get(key);
  }

  updateStatus(state) {
    const {
      name, id, lat, lng, timestamp, battery, batteryMv, speed, signal, status,
      wifiRssi, hasLocation, gpsFix, gpsEnabled, fixAgeSec, satellites, hdop,
      satsInView, fixType, accuracyM, charging, noBattery, batteryLow, gnss, source, moving, wifiMatch, best,
      simReady, gsmRegistered, gsmCsq, modemOk
    } = state;
    const reported = Boolean(timestamp);

    setText("statChild", name || "Guardian Beacon");
    if (id) setText("deviceIdLabel", id);

    const [badgeText, badgeTone] = STATUS_BADGE[status] || STATUS_BADGE.Waiting;
    setText("deviceOnlinePill", badgeText);
    setTone("deviceOnlinePill", badgeTone);

    // Location
    const coords = hasLocation && lat != null && lng != null ? `${lat.toFixed(5)}, ${lng.toFixed(5)}` : "—";
    setText("statCoords", coords);
    const copyBtn = $("btnCopyCoords");
    if (copyBtn) copyBtn.disabled = coords === "—";

    if (!reported) setText("statGps", "—");
    else if (gpsFix) setText("statGps", fixType ? `Fixed · ${fixType}` : "Fixed");
    else if (gpsEnabled === false || modemOk === false) setText("statGps", "Unavailable");
    else if (hasLocation && fixAgeSec != null) setText("statGps", `Searching · ${formatAge(fixAgeSec * 1000)}`);
    else setText("statGps", "Searching");

    // Satellites used in the fix / in view (firmware 1.3.1+ reports both).
    if (!reported || (satellites == null && satsInView == null)) setText("statSats", "—");
    else if (satsInView != null) setText("statSats", `${satellites ?? 0} used / ${satsInView} in view`);
    else setText("statSats", `${satellites} used`);
    setTone("statSats", !reported ? "" : (satellites ?? 0) >= 6 ? "ok" : (satellites ?? 0) >= 4 ? "" : "warn");

    this.renderGnss(reported, gpsFix, gnss, satsInView, modemOk);
    this.renderSource({ reported, status, hasLocation, gpsFix, fixAgeSec, gnss, satsInView, moving, source, wifiMatch, best });
    this.renderWifiLine(state);

    // Firmware 1.6 reports 0 when the device is still (GNSS speed noise removed).
    setText("statSpeed", !gpsFix || speed == null ? "—"
      : Number(speed) < 0.5 ? "0 km/h · not moving" : `${Number(speed).toFixed(1)} km/h`);
    // Firmware 1.3.1 reports the filtered position's error; older firmware
    // only HDOP (× ~5 m is a common rough estimate for consumer GPS).
    const accuracy = accuracyM != null ? accuracyM : hdop != null && hdop > 0 ? hdop * 5 : null;
    setText("statAccuracy", gpsFix && accuracy != null ? `±${Math.max(2, Math.round(accuracy))} m` : "—");

    // Battery
    if (noBattery) {
      setText("statBattery", "No battery · external power");
      setTone("rowBattery", "neutral");
    } else if (battery != null) {
      const volts = batteryMv ? ` · ${(batteryMv / 1000).toFixed(2)} V` : "";
      const tag = charging ? " · Charging" : batteryLow ? " · Low" : "";
      setText("statBattery", `${battery}%${volts}${tag}`);
      setTone("rowBattery", charging ? "ok" : batteryLow || battery <= 20 ? "danger" : battery <= 35 ? "warn" : "ok");
    } else {
      setText("statBattery", reported ? "Not reported" : "—");
      setTone("rowBattery", "neutral");
    }

    // Wi-Fi (the device's uplink)
    const quality = wifiQuality(wifiRssi);
    if (reported && quality) {
      setText("statNetwork", `${quality[0]} · ${wifiRssi} dBm`);
      setTone("rowWifi", status === "Online" ? quality[1] : "neutral");
    } else {
      setText("statNetwork", "—");
      setTone("rowWifi", "neutral");
    }

    // Cellular (A9G SIM / GSM)
    if (!reported) {
      setText("statSignal", "—");
      setTone("rowCellular", "neutral");
    } else if (modemOk === false) {
      setText("statSignal", "Unavailable");
      setTone("rowCellular", "danger");
    } else if (simReady === false) {
      setText("statSignal", signal && signal !== "Unknown" ? signal : "No SIM");
      setTone("rowCellular", "warn");
    } else if (gsmRegistered === false) {
      setText("statSignal", "Searching network");
      setTone("rowCellular", "warn");
    } else {
      setText("statSignal", `${signal || "—"}${gsmCsq != null ? ` · CSQ ${gsmCsq}` : ""}`);
      setTone("rowCellular", signal === "Weak" ? "warn" : signal ? "ok" : "neutral");
    }

    // Modem
    if (modemOk == null) {
      setText("statModem", "—");
      setTone("rowModem", "neutral");
    } else {
      setText("statModem", modemOk ? "Responding" : "Not responding");
      setTone("rowModem", modemOk ? "ok" : "danger");
    }

    this.renderDiagnostics(state);
  }

  // Where the shown position comes from, and whether it is measured now:
  // "GPS · Outdoor · Live" / "Last known · 3 min old · No sky view".
  // Indoor/outdoor is inferred from satellite reception, not measured.
  renderSource({ reported, status, hasLocation, gpsFix, fixAgeSec, gnss, satsInView, moving, source, wifiMatch, best }) {
    const el = $("locSource");
    if (!el) return;
    if (!reported || (!hasLocation && !wifiMatch)) {
      el.hidden = true;
      return;
    }
    // The location engine picked a Wi-Fi place (better than an old GPS point).
    if (best?.source === "wifi" && status === "Online") {
      setText("locSource", `Wi-Fi · ${best.exact ? "At" : "Near"} ${best.place} · Indoor`);
      setTone("locSource", best.exact ? "ok" : "warn");
      el.title = `Estimated from nearby Wi-Fi (${Math.round(best.confidence * 100)}% sure), not a GPS measurement`;
      el.hidden = false;
      return;
    }
    const noSky = gnss ? !(gnss.tracked > 0) && (satsInView ?? 0) === 0 : false;
    let text;
    let tone;
    if (gpsFix && status === "Online") {
      text = `GPS · Outdoor · ${moving ? "Moving" : "Live"}`;
      tone = "ok";
    } else if (gpsFix) {
      text = "GPS · Delayed";
      tone = "warn";
    } else {
      const age = fixAgeSec != null ? ` · ${formatAge(fixAgeSec * 1000).replace(" ago", " old")}` : "";
      text = `Last known${age}${noSky ? " · No sky view (indoors?)" : ""}`;
      tone = "warn";
    }
    if (source && source !== "gnss" && source !== "last_known") text = `${source} · ${text}`;
    setText("locSource", text);
    setTone("locSource", tone);
    el.title = "Measured now (GPS) or last known position; indoor/outdoor is inferred from satellite reception";
    el.hidden = false;
  }

  // What nearby Wi-Fi says, shown even while GPS is used, so recognition
  // can be checked anywhere: "Wi-Fi: at Home (92% sure) · GPS used".
  renderWifiLine({ timestamp, wifi, wifiMatch, best }) {
    const el = $("statWifi");
    if (!el) return;
    if (!timestamp || !wifi) {
      el.hidden = true;
      return;
    }
    let text;
    if (wifiMatch) {
      text = `Wi-Fi: ${wifiMatch.exact ? "at" : "near"} ${wifiMatch.place} (${Math.round(wifiMatch.confidence * 100)}% sure)`;
      if (best && best.source !== "wifi") text += best.source === "gnss" ? " · GPS is more precise here" : "";
    } else {
      text = `Wi-Fi: ${wifi.count ?? wifi.scan.length} networks heard · no recorded place recognised`;
    }
    setText("statWifiText", text);
    el.hidden = false;
  }

  // Per-system line and reception hint: "GPS 6/10 · BeiDou 3/7 · signal 36 dB-Hz (strong)".
  // C/N0 of the strongest satellites says how well the antenna receives:
  // >= 35 strong, 28-34 fair, below 28 weak (fixes slow and less accurate).
  renderGnss(reported, gpsFix, gnss, satsInView, modemOk) {
    const el = $("statGnss");
    if (!el) return;
    if (!reported || !gnss || modemOk === false) {
      el.hidden = true;
      return;
    }

    let text;
    let tone = "neutral";
    if ((satsInView ?? 0) === 0 && !(gnss.tracked > 0)) {
      text = "No satellites received. Check that the antenna is on the A9G's GPS connector and has open sky (not under a concrete roof).";
      tone = "warn";
    } else {
      const parts = gnss.systems
        .filter((s) => (s.view ?? 0) > 0 || (s.used ?? 0) > 0)
        .map((s) => `${s.label} ${s.used ?? 0}/${s.view ?? 0}`);
      if (gnss.snrAvg != null) {
        const label = gnss.snrAvg >= 35 ? "strong" : gnss.snrAvg >= 28 ? "fair" : "weak";
        parts.push(`signal ${gnss.snrAvg} dB-Hz (${label})`);
        tone = gnss.snrAvg >= 35 ? "ok" : gnss.snrAvg >= 28 ? "neutral" : "warn";
        if (gnss.snrAvg < 28) parts.push("move the antenna to open sky for better accuracy");
      }
      text = `${parts.join(" · ")}${gpsFix ? "" : " · no fix yet"}`;
    }
    setText("statGnss", text);
    setTone("statGnss", tone);
    el.title = "Satellites used / in view per system, and signal strength of the 4 strongest";
    el.hidden = false;
  }

  // Called every second; cheap (one text node).
  updateLastSeen(timestamp, nowMs) {
    setText("statUpdated", timestamp ? `${formatAge(nowMs - timestamp)} · ${formatTime(timestamp)}` : "—");
  }

  setNotice(message, tone = "info") {
    const el = $("feedNotice");
    if (!el) return;
    if (el.textContent !== (message || "")) el.textContent = message || "";
    el.hidden = !message;
    if (el.dataset.tone !== tone) el.dataset.tone = tone;
  }

  renderDiagnostics({ fw, uptimeSec, heartbeatSec, simStatus, diag }) {
    const rows = [
      ["Firmware", fw || "—"],
      ["Uptime", formatDuration(uptimeSec)],
      ["Heartbeat", heartbeatSec ? `every ${heartbeatSec} s` : "—"],
      ["SIM (modem reply)", simStatus || "—"]
    ];
    if (diag) {
      rows.push(
        ["Last reset", String(diag.resetReason || "—").replace(/_/g, " ")],
        ["Boot count", diag.bootCount ?? "—"],
        ["Free memory", diag.heapFree != null ? `${Math.round(diag.heapFree / 1024)} KB (min ${Math.round((diag.heapMin || 0) / 1024)} KB)` : "—"],
        ["Uploads", `${diag.uploadsOk ?? 0} ok · ${diag.uploadsFailed ?? 0} failed`],
        ["Wi-Fi reconnects", diag.wifiReconnects ?? "—"],
        ["Clock", diag.timeSynced ? "Synchronized" : "Not synchronized"]
      );
      if (diag.batteryModemPct != null) rows.push(["Battery (modem estimate)", `${diag.batteryModemPct}%`]);
      // Firmware 1.3: how quickly the device reached the dashboard.
      if (diag.bootOnlineMs != null) rows.push(["Online after boot", `${(diag.bootOnlineMs / 1000).toFixed(1)} s`]);
      if (diag.linkOnlineMs != null) rows.push(["Wi-Fi link to online", `${(diag.linkOnlineMs / 1000).toFixed(1)} s`]);
    }

    const key = JSON.stringify(rows);
    if (key === this.diagKey) return;
    this.diagKey = key;

    const list = $("diagList");
    if (!list) return;
    const frag = document.createDocumentFragment();
    rows.forEach(([label, value]) => {
      const dt = document.createElement("dt");
      dt.textContent = label;
      const dd = document.createElement("dd");
      dd.textContent = String(value);
      frag.append(dt, dd);
    });
    list.replaceChildren(frag);
  }

  // mode: "live" (last 24 h) or "day" (one chosen day, label e.g. "Tue 25 Nov").
  renderHistoryList(points, { mode = "live", label = "", loading = false } = {}) {
    const list = $("historyList");
    if (!list) return;
    points = points || [];

    const recent = points.slice(-HISTORY_ROWS).reverse();
    const key = `${mode}|${label}|${loading}|${points.length}|${recent.map((p) => p.key ?? p.timestamp).join("|")}`;
    if (key === this.historyKey && list.childElementCount > 0) return;
    this.historyKey = key;

    setText("historyCount", points.length ? `${points.length} point${points.length === 1 ? "" : "s"}` : "");
    setText("historySummary", loading ? `Loading ${label}…` : this.historySummary(points, mode, label));

    if (loading || recent.length === 0) {
      const li = document.createElement("li");
      li.className = "empty";
      li.textContent = loading
        ? "Loading locations…"
        : mode === "day"
          ? "No locations were recorded on this day."
          : "No locations in the last 24 hours. They appear once the device has a GPS fix.";
      list.replaceChildren(li);
      return;
    }

    const frag = document.createDocumentFragment();
    recent.forEach((p) => {
      const li = document.createElement("li");
      const rowKey = String(p.key ?? p.timestamp);
      li.dataset.key = rowKey;
      li.dataset.lat = p.lat;
      li.dataset.lng = p.lng;
      li.tabIndex = 0;
      li.title = "Show on the map with its place name";
      const time = document.createElement("span");
      time.className = "h-time";
      time.textContent = formatTime(p.timestamp);
      const speed = document.createElement("span");
      speed.className = "h-speed";
      speed.textContent = p.speed != null ? `${Number(p.speed).toFixed(0)} km/h` : "";
      const coords = document.createElement("span");
      coords.className = "h-coords";
      coords.textContent = `${p.lat.toFixed(5)}, ${p.lng.toFixed(5)}`;
      li.append(time, speed, coords);
      if (this.historyPlaces.has(rowKey)) {
        const place = document.createElement("span");
        place.className = "h-place";
        place.textContent = this.historyPlaces.get(rowKey);
        li.appendChild(place);
      }
      frag.appendChild(li);
    });
    if (points.length > recent.length) {
      const li = document.createElement("li");
      li.className = "empty";
      li.textContent = `Latest ${recent.length} of ${points.length} listed; all are on the map.`;
      frag.appendChild(li);
    }
    list.replaceChildren(frag);
  }

  historySummary(points, mode, label) {
    if (!points.length) return mode === "day" ? label : "";
    let travelled = 0;
    for (let i = 1; i < points.length; i++) {
      const a = points[i - 1];
      const b = points[i];
      if (a.timestamp && b.timestamp && b.timestamp - a.timestamp > MAX_TRAVEL_GAP_MS) continue;
      travelled += distanceM(a.lat, a.lng, b.lat, b.lng);
    }
    const first = points[0].timestamp;
    const last = points[points.length - 1].timestamp;
    const short = (ts) => (ts ? new Date(ts).toLocaleTimeString([], { hour: "2-digit", minute: "2-digit" }) : "—");
    const span = `${short(first)}–${short(last)}`;
    return `${mode === "day" ? `${label} · ` : "Last 24 h · "}${span} · about ${formatDistance(travelled)} travelled`;
  }
}
