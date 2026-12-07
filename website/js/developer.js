/* =========================================================
   DEVELOPER PAGE — "Device check"
   Plain-language view of how the location reaches the guardian, SOS
   readiness, location quality, connection and power, with the technical
   values folded away at the bottom. Uses the same data services as the
   dashboard (sign-in is shared). Disabled when
   APP_CONFIG.features.developerMode is false (production builds).
   ========================================================= */

import { APP_CONFIG } from "./config.js";
import { demoDataService } from "./demoData.js";
import { liveDataService } from "./services/liveDataService.js";
import { FP, createScanBuffer, formatBssid, matchScan } from "./services/wifiLocator.js";
import { SOURCE_LABEL, createLocationEngine } from "./services/locationEngine.js";

const $ = (id) => document.getElementById(id);
const MAX_SAMPLES = 20;

let service;
let telemetry = {};
let connection = { state: APP_CONFIG.USE_LIVE_DATA ? "connecting" : "live" };
let sosRaw = null;
let zoneRaw = null;
let zones = [];
let places = [];
let wifiResult = { match: null, candidates: [] };
const scanBuffer = createScanBuffer();
let mergedScan = [];
const engine = createLocationEngine();
let best = null;
let samples = [];          // { at, interval, delay }
let lastTimestamp = null;
let selectedStep = null;   // index chosen by the user in the flow

const now = () => service?.serverNow?.() ?? Date.now();

// ---------------------------------------------------------
// Plain-language helpers
// ---------------------------------------------------------

function ago(ms) {
  if (ms == null) return "—";
  const s = Math.round(ms / 1000);
  if (s < 5) return "just now";
  if (s < 60) return `${s} s ago`;
  if (s < 3600) return `${Math.floor(s / 60)} min ago`;
  return `${Math.floor(s / 3600)} h ago`;
}

function duration(sec) {
  if (sec == null) return "—";
  const h = Math.floor(sec / 3600);
  const m = Math.floor((sec % 3600) / 60);
  return h ? `${h} h ${m} min` : `${m} min ${sec % 60} s`;
}

function secs(ms) {
  return ms == null ? "—" : ms < 10000 ? `${(ms / 1000).toFixed(1)} s` : `${Math.round(ms / 1000)} s`;
}

function clock(ts) {
  return ts ? new Date(ts).toLocaleTimeString([], { hour: "2-digit", minute: "2-digit", second: "2-digit" }) : "—";
}

const RESET_REASONS = {
  power_on: "Switched on normally",
  external: "Reset button pressed",
  software: "Restarted by its own software (update or recovery)",
  panic: "Crashed and restarted (software error)",
  interrupt_watchdog: "Froze and was restarted automatically",
  task_watchdog: "Froze and was restarted automatically",
  watchdog: "Froze and was restarted automatically",
  deep_sleep: "Woke up from sleep",
  brownout: "Power dropped too low and it restarted",
  unknown: "Unknown"
};

// Network release causes (AT+CEER, 3GPP 24.008) in everyday words.
function plainCallReason(reason) {
  if (!reason) return null;
  const r = reason.toLowerCase();
  const map = [
    ["normal call clearing", "The call ended normally (someone hung up)."],
    ["user busy", "The guardian's phone was busy."],
    ["no user responding", "The guardian's phone did not respond (switched off or no signal)."],
    ["no answer", "The guardian's phone rang but nobody answered."],
    ["call rejected", "The call was rejected."],
    ["unassigned", "The number does not exist. Check the guardian number."],
    ["no route", "The network could not reach that number."],
    ["barred", "Calls from this SIM are barred. Contact the operator."],
    ["operator determined barring", "The operator blocked the call (often no balance or outgoing calls off)."],
    ["insufficient", "Not enough balance on the SIM."],
    ["network out of order", "The mobile network had a problem."],
    ["temporary failure", "Temporary network problem. Try again."],
    ["congestion", "The network was busy. Try again."],
    ["invalid number", "The number format is wrong."],
    ["destination out of order", "The guardian's phone is unreachable."]
  ];
  const hit = map.find(([key]) => r.includes(key));
  return hit ? hit[1] : `Network said: "${reason}".`;
}

// Tone: ok | warn | bad | off (no data)
function bars(el, level) {
  el.querySelectorAll("i").forEach((bar, i) => bar.classList.toggle("on", i < level));
  el.dataset.level = String(level);
}

function snrLevel(snr) {
  if (snr == null) return [0, "No signal", "bad"];
  if (snr >= 38) return [4, "Strong", "ok"];
  if (snr >= 32) return [3, "Good", "ok"];
  if (snr >= 26) return [2, "Fair", "warn"];
  return [1, "Weak", "warn"];
}

function rssiLevel(rssi) {
  if (!rssi) return [0, "—", "off"];
  if (rssi >= -60) return [4, "Excellent", "ok"];
  if (rssi >= -70) return [3, "Good", "ok"];
  if (rssi >= -80) return [2, "Fair", "warn"];
  return [1, "Weak", "bad"];
}

function accuracyLabel(m) {
  if (m == null) return ["—", "off"];
  if (m <= 5) return ["Excellent (like a phone outdoors)", "ok"];
  if (m <= 10) return ["Good", "ok"];
  if (m <= 25) return ["Fair", "warn"];
  return ["Poor", "bad"];
}

// ---------------------------------------------------------
// The six steps
// ---------------------------------------------------------

function flowSteps(t) {
  const reported = Boolean(t.timestamp);
  const used = t.gnss?.systems?.length
    ? t.gnss.systems.reduce((s, x) => s + (x.used ?? 0), 0)
    : t.satellites ?? 0;
  const inView = t.satsInView ?? 0;
  const [, snrText] = snrLevel(t.gnss?.snrAvg);
  const [, wifiText] = rssiLevel(t.wifiRssi);
  const age = t.timestamp ? now() - t.timestamp : null;

  const off = (title, icon, what) => ({ title, icon, tone: "off", value: "No data yet", what, now: "Waiting for the device.", fix: "" });
  if (!reported) {
    return [
      off("Satellites", "🛰", "GPS (USA) and BeiDou (China) satellites send timing signals from space."),
      off("GPS receiver", "📡", "The antenna and the A9G module listen to the satellites and work out the position."),
      off("Tracker brain", "🧠", "The ESP32 checks the position, smooths out GPS wobble and decides when to send it."),
      off("Wi-Fi", "📶", "The ESP32 sends the position to the internet over Wi-Fi."),
      off("Cloud", "☁", "Firebase stores the latest position and history and passes it on instantly."),
      off("Your screen", "📱", "This dashboard listens to the cloud and shows changes as they happen.")
    ];
  }

  return [
    {
      title: "Satellites",
      icon: "🛰",
      tone: used >= 4 ? "ok" : inView > 0 ? "warn" : "bad",
      value: inView === 0 && used === 0 ? "None received" : `${used} used of ${inView}`,
      what: "GPS (USA) and BeiDou (China) satellites send timing signals from space. At least 4 are needed for a position.",
      now: inView === 0 && used === 0 ? "No satellite can be heard right now." : `${used} satellites are used for the position; signal is ${snrText.toLowerCase()}.`,
      fix: used >= 4 ? "" : "Satellite signals do not pass through roofs. Move the device (antenna side up) to open sky or a window."
    },
    {
      title: "GPS receiver",
      icon: "📡",
      tone: t.modemOk === false ? "bad" : t.gpsFix ? "ok" : "warn",
      value: t.modemOk === false ? "Not responding" : t.gpsFix ? `Found ±${t.accuracyM ?? "?"} m` : "Searching",
      what: "The antenna and the A9G module listen to the satellites and work out the position once per second.",
      now: t.modemOk === false ? "The A9G module is not answering."
        : t.gpsFix ? `Position found (${t.fixType || "fix"}), about ±${t.accuracyM ?? "?"} m.`
          : "Still searching. The map shows the last known position meanwhile.",
      fix: t.modemOk === false ? "Check the A9G power (power key or supply) and its wires." : t.gpsFix ? "" : "Give it open sky; a first fix can take a few minutes."
    },
    {
      title: "Tracker brain",
      icon: "🧠",
      tone: t.hasLocation ? (t.source === "gnss" ? "ok" : "warn") : "warn",
      value: t.heartbeatSec ? `Sends every ${t.heartbeatSec} s` : "Running",
      what: "The ESP32 checks each position, smooths out GPS wobble and decides how often to send: every 2 s when moving, less often when still. It also listens to nearby Wi-Fi, which recognises recorded indoor places when GPS cannot see the sky.",
      now: `${t.moving ? "Moving" : "Not moving"}, so it sends every ${t.heartbeatSec ?? "?"} s. ${t.source === "gnss" ? "The position is fresh." : "No fresh position; it sends the last known one."}`,
      fix: ""
    },
    {
      title: "Wi-Fi",
      icon: "📶",
      tone: t.status === "Online" ? (t.wifiRssi && t.wifiRssi < -80 ? "warn" : "ok") : t.status === "Stale" ? "warn" : "bad",
      value: t.status === "Offline" ? "Not connected" : `${wifiText} signal`,
      what: "The ESP32 sends the position to the internet over the Wi-Fi network it knows. (Mobile data is not used for this yet.)",
      now: t.status === "Offline" ? "No updates are arriving, so the device is probably off or out of Wi-Fi range." : `Connected; the Wi-Fi signal is ${wifiText.toLowerCase()}.`,
      fix: t.status === "Offline" ? "Check the device has power and is near its Wi-Fi network (2.4 GHz)." : ""
    },
    {
      title: "Cloud",
      icon: "☁",
      tone: t.status === "Online" ? "ok" : t.status === "Stale" ? "warn" : "bad",
      value: `Updated ${ago(age)}`,
      what: "Firebase stores the latest position and history and passes every change on to your screen instantly.",
      now: `Last update ${ago(age)}${samples.length ? `; updates take about ${secs(average(samples.map((s) => s.delay)))} to arrive` : ""}.`,
      fix: t.status === "Online" ? "" : "Updates are late. See the Wi-Fi step."
    },
    {
      title: "Your screen",
      icon: "📱",
      tone: connection.state === "live" ? "ok" : connection.state === "connecting" ? "warn" : "bad",
      value: connection.state === "live" ? "Connected" : connection.state === "signed-out" ? "Signed out" : connection.state === "connecting" ? "Connecting" : "No access",
      what: "This page listens to the cloud and redraws as soon as something changes.",
      now: connection.state === "live" ? "Connected and listening." : connection.message || "Not connected.",
      fix: connection.state === "signed-out" ? "Sign in on the dashboard first." : ""
    }
  ];
}

function average(list) {
  const valid = list.filter((v) => v != null);
  return valid.length ? valid.reduce((a, b) => a + b, 0) / valid.length : null;
}

// ---------------------------------------------------------
// Rendering
// ---------------------------------------------------------

function render() {
  const t = telemetry;
  const steps = flowSteps(t);
  renderVerdict(t, steps);
  renderFlow(steps);
  renderSos(t);
  renderLocation(t);
  renderConnection(t);
  renderDevice(t);
  renderTechnical(t);
}

function renderVerdict(t, steps) {
  const card = $("dpVerdict");
  const issues = steps.filter((s) => s.tone === "bad" || s.tone === "warn");
  let tone;
  let title;
  let text;

  if (!t.timestamp) {
    tone = "neutral";
    title = connection.state === "signed-out" ? "Please sign in" : "Waiting for the device…";
    text = connection.state === "signed-out"
      ? "Sign in on the dashboard, then come back to this page."
      : "The first update usually arrives within a few seconds.";
  } else if (t.status === "Offline") {
    tone = "bad";
    title = "The device is offline";
    text = `No update for ${ago(now() - t.timestamp).replace(" ago", "")}. It may be switched off or out of Wi-Fi range.`;
  } else if (!issues.length) {
    tone = "ok";
    title = "Everything is working";
    text = "The device is online, knows where it is and is ready for SOS.";
  } else {
    tone = issues.some((s) => s.tone === "bad") ? "bad" : "warn";
    title = issues.length === 1 ? "1 thing needs attention" : `${issues.length} things need attention`;
    text = "The device is online. Details and what to do:";
  }

  card.dataset.tone = tone;
  $("dpVerdictTitle").textContent = title;
  $("dpVerdictText").textContent = text;
  const list = $("dpIssues");
  list.replaceChildren(...(t.timestamp && t.status !== "Offline" ? issues : []).map((s) => {
    const li = document.createElement("li");
    li.innerHTML = "<strong></strong> <span></span>";
    li.querySelector("strong").textContent = `${s.title}:`;
    li.querySelector("span").textContent = `${s.now} ${s.fix}`.trim();
    return li;
  }));
}

function renderFlow(steps) {
  const list = $("dpFlow");
  const hadFocus = list.contains(document.activeElement);
  if (selectedStep == null || selectedStep >= steps.length) {
    const firstProblem = steps.findIndex((s) => s.tone === "bad" || s.tone === "warn");
    selectedStep = firstProblem >= 0 ? firstProblem : 0;
  }

  list.replaceChildren(...steps.map((step, i) => {
    const li = document.createElement("li");
    const button = document.createElement("button");
    button.type = "button";
    button.className = "dp-step";
    button.dataset.tone = step.tone;
    button.setAttribute("aria-pressed", String(i === selectedStep));
    button.innerHTML = '<span class="dp-step-icon" aria-hidden="true"></span><span class="dp-step-title"></span><span class="dp-step-value"></span>';
    button.querySelector(".dp-step-icon").textContent = step.icon;
    button.querySelector(".dp-step-title").textContent = `${i + 1}. ${step.title}`;
    button.querySelector(".dp-step-value").textContent = step.value;
    button.addEventListener("click", () => {
      selectedStep = i;
      render();
    });
    li.appendChild(button);
    return li;
  }));
  // The buttons are rebuilt every second; keep keyboard focus on the chosen one.
  if (hadFocus) list.querySelectorAll(".dp-step")[selectedStep]?.focus({ preventScroll: true });

  const s = steps[selectedStep];
  const box = $("dpExplain");
  box.dataset.tone = s.tone;
  box.innerHTML = "<h3></h3><p class='dp-what'></p><p class='dp-now'></p><p class='dp-fix'></p>";
  box.querySelector("h3").textContent = `${selectedStep + 1}. ${s.title}`;
  box.querySelector(".dp-what").textContent = s.what;
  box.querySelector(".dp-now").textContent = `Right now: ${s.now}`;
  const fix = box.querySelector(".dp-fix");
  fix.textContent = s.fix ? `What to do: ${s.fix}` : "";
  fix.hidden = !s.fix;
}

function check(label, ok, detail, warnOnly = false) {
  const li = document.createElement("li");
  li.dataset.tone = ok == null ? "off" : ok ? "ok" : warnOnly ? "warn" : "bad";
  li.innerHTML = '<span class="dp-check-mark" aria-hidden="true"></span><span><strong></strong><span></span></span>';
  li.querySelector(".dp-check-mark").textContent = ok == null ? "…" : ok ? "✓" : "!";
  li.querySelector("strong").textContent = label;
  li.querySelector("span span").textContent = detail;
  return li;
}

function renderSos(t) {
  const reported = Boolean(t.timestamp);
  const simOk = reported ? t.simReady === true : null;
  const netOk = reported ? t.gsmRegistered === true : null;
  const signal = t.gsmCsq;
  const signalOk = signal == null ? null : signal >= 10;
  const gpsOk = reported ? t.gpsFix === true : null;

  $("dpSosChecks").replaceChildren(
    check("SIM card", simOk, simOk ? "Ready" : reported ? `Not ready (${t.simStatus || "no SIM"}). SMS and calls cannot work.` : "—"),
    check("Mobile network", netOk, netOk ? "Registered (2G)" : reported ? "Not registered. The SIM needs a 2G network (Airtel works, Jio does not)." : "—"),
    check("Network signal", signalOk, signal == null ? "Unknown" : `${t.signal || ""} (${signal} of 31)${signal < 10 ? ": weak, calls may fail" : ""}`, true),
    check("Current location", gpsOk, gpsOk ? "Fresh GPS position, sent with the SMS" : reported ? "No fresh GPS: the SMS will carry the last known position" : "—", true)
  );

  let verdict;
  if (!reported) verdict = "";
  else if (simOk && netOk) verdict = `Ready. SOS sends a text message within about 5 seconds and then calls the guardian${gpsOk ? ", with the current location" : ", with the last known location"}.`;
  else verdict = "Not ready: SMS and calls need a working SIM on a 2G network. The dashboard alert still works over Wi-Fi.";
  $("dpSosVerdict").textContent = verdict;

  // Last SOS as a timeline
  const s = sosRaw;
  const timeline = $("dpSosTimeline");
  if (!s) {
    timeline.replaceChildren(stepItem("No SOS since this page opened", "off"));
    $("dpSosReason").textContent = "";
    return;
  }
  const items = [stepItem(`Button held · ${clock(s.timestamp)}`, "ok")];
  if (s.stage !== "triggered") {
    items.push(stepItem(s.smsSent ? "Text message sent" : "Text message not sent", s.smsSent ? "ok" : "bad"));
  }
  const who = s.callGuardian ? `guardian ${s.callGuardian}` : "guardian";
  const callSteps = {
    dialing: [`Calling ${who}…`, "warn"],
    ringing: [`${who[0].toUpperCase()}${who.slice(1)}'s phone ringing`, "warn"],
    answered: ["Call answered", "ok"],
    ended: [`Call answered and ended${s.callDurationSec != null ? ` (${s.callDurationSec} s)` : ""}`, "ok"],
    no_answer: ["Call not answered", "bad"],
    failed: ["Call could not be made", "bad"],
    unconfirmed: ["Call placed (answer not reported)", "warn"]
  };
  if (callSteps[s.callState]) items.push(stepItem(...callSteps[s.callState]));
  if (s.stage === "completed") items.push(stepItem(s.active === false ? "Finished · acknowledged" : "Finished", "ok"));
  timeline.replaceChildren(...items);

  const reason = plainCallReason(s.callEndReason);
  $("dpSosReason").textContent = reason ? `Why the call ended: ${reason}` : s.callState === "no_answer"
    ? "The network did not give a reason (firmware before this diagnostic, or none reported)."
    : "";
}

function stepItem(text, tone) {
  const li = document.createElement("li");
  li.dataset.tone = tone;
  li.textContent = text;
  return li;
}

function computeWifi(t) {
  mergedScan = scanBuffer.add(t.wifi, now());
  if (t.wifiFix) {
    wifiResult = { match: t.wifiFix, candidates: mergedScan.length && places.length ? matchScan(mergedScan, places).candidates : [] };
  } else if (mergedScan.length && places.length && (t.wifi.scanAgeSec ?? 0) <= FP.maxScanAgeSec) {
    wifiResult = matchScan(mergedScan, places);
  } else {
    wifiResult = { match: null, candidates: [] };
  }
}

function wifiSentence(t) {
  const m = wifiResult.match;
  if (!t.wifi) return "No Wi-Fi scans (needs firmware 1.5)";
  if (!places.length) return `Hears ${t.wifi.count ?? t.wifi.scan.length} networks · no places recorded yet`;
  if (m) return `${m.exact ? "At" : "Near"} ${m.place} · ${Math.round(m.confidence * 100)}% sure, ${m.common} networks match${m.by === "device" ? " (device)" : ""}`;
  return "Not at a recorded place (or not sure enough)";
}

function renderLocation(t) {
  const [label, tone] = accuracyLabel(t.gpsFix ? t.accuracyM : null);
  $("dpAccuracy").textContent = t.gpsFix && t.accuracyM != null ? `±${t.accuracyM} m` : t.hasLocation ? "Last known" : "—";
  $("dpAccuracyLabel").textContent = t.gpsFix ? `accuracy · ${label}` : t.hasLocation ? `from ${ago(t.fixAgeSec * 1000)}` : "no position yet";
  $("dpAccuracy").dataset.tone = t.gpsFix ? tone : "warn";

  const [level, snrText, snrTone] = snrLevel(t.gnss?.snrAvg);
  bars($("dpSignalBars"), level);
  $("dpSignalBars").dataset.tone = snrTone;
  $("dpSignalText").textContent = t.gnss?.snrAvg != null ? `${snrText} (${t.gnss.snrAvg} dB-Hz)` : t.timestamp ? "No signal" : "—";

  const systems = t.gnss?.systems?.length ? t.gnss.systems : [];
  $("dpSystems").replaceChildren(...systems.map((s) => {
    const row = document.createElement("div");
    row.className = "dp-system";
    const pct = s.view ? Math.round(((s.used ?? 0) / s.view) * 100) : 0;
    row.innerHTML = "<span></span><div class='dp-progress'><span></span></div><strong></strong>";
    row.querySelector("span").textContent = s.label;
    row.querySelector(".dp-progress span").style.width = `${pct}%`;
    row.querySelector("strong").textContent = `${s.used ?? 0} used / ${s.view ?? 0} seen`;
    return row;
  }));

  const noSky = t.timestamp && !(t.gnss?.tracked > 0) && (t.satsInView ?? 0) === 0;
  $("dpLocFacts").replaceChildren(
    fact("Where", t.gpsFix ? "Outdoors (satellites in view)" : noSky ? "Probably indoors (no satellites heard)" : "—"),
    fact("Fix type", t.fixType === "3D" ? "3D (best)" : t.fixType === "2D" ? "2D (fewer satellites)" : "—"),
    fact("Speed", t.gpsFix && t.speed != null ? `${Number(t.speed).toFixed(1)} km/h${t.moving ? " (moving)" : ""}` : "—"),
    fact("Indoor (Wi-Fi)", wifiSentence(t)),
    fact("Position shown to guardians", best
      ? `${SOURCE_LABEL[best.source]}${best.place ? ` (${best.exact ? "at" : "near"} ${best.place})` : ""} · ±${best.accuracyM} m${best.fresh ? "" : ` · ${ago(best.ageSec * 1000)}`}`
      : "—"),
    fact("Mobile cell", t.raw?.cell ? `MCC ${t.raw.cell.mcc} · MNC ${t.raw.cell.mnc} · area ${t.raw.cell.lac} · cell ${t.raw.cell.cid}` : "—")
  );
}

function renderConnection(t) {
  const intervals = samples.map((s) => s.interval).filter((v) => v != null);
  const avgInterval = average(intervals);
  $("dpEvery").textContent = avgInterval != null ? secs(avgInterval) : t.heartbeatSec ? `${t.heartbeatSec} s` : "—";

  const [level, text, tone] = rssiLevel(t.wifiRssi);
  bars($("dpWifiBars"), level);
  $("dpWifiBars").dataset.tone = tone;
  $("dpWifiText").textContent = t.wifiRssi ? `${text} (${t.wifiRssi} dBm)` : "—";

  const d = t.diag || {};
  const total = (d.uploadsOk ?? 0) + (d.uploadsFailed ?? 0);
  $("dpConnFacts").replaceChildren(
    fact("Delay to this screen", samples.length ? `${secs(average(samples.map((s) => s.delay)))} on average` : "—"),
    fact("Sending", t.moving ? "Every 2 s (moving)" : t.heartbeatSec ? `Every ${t.heartbeatSec} s (not moving)` : "—"),
    fact("Uploads that worked", total ? `${Math.round(((d.uploadsOk ?? 0) / total) * 100)} % of ${total}` : "—"),
    fact("Wi-Fi reconnects", d.wifiReconnects != null ? String(d.wifiReconnects) : "—"),
    fact("Online after switch-on", d.bootOnlineMs != null ? secs(d.bootOnlineMs) : "—")
  );
}

function renderDevice(t) {
  const d = t.diag || {};
  if (t.noBattery) {
    $("dpBattery").textContent = "External power";
    $("dpBatteryLabel").textContent = "no battery reported";
  } else {
    $("dpBattery").textContent = t.battery != null ? `${t.battery}%` : "—";
    $("dpBatteryLabel").textContent = t.charging ? "battery · charging" : t.batteryLow ? "battery · low, charge soon" : "battery";
  }
  $("dpBattery").dataset.tone = t.battery == null ? "off" : t.charging ? "ok" : t.battery <= 20 ? "bad" : t.battery <= 35 ? "warn" : "ok";
  $("dpBatteryBar").style.width = `${t.battery ?? 0}%`;
  $("dpBatteryBar").dataset.tone = $("dpBattery").dataset.tone;

  const heapPct = d.heapFree && d.heapMin ? Math.round((d.heapMin / d.heapFree) * 100) : null;
  $("dpDeviceFacts").replaceChildren(
    fact("Running for", duration(t.uptimeSec)),
    fact("Last restart", RESET_REASONS[d.resetReason] || d.resetReason || "—"),
    fact("Times switched on", d.bootCount != null ? String(d.bootCount) : "—"),
    fact("Free memory", d.heapFree != null ? `${Math.round(d.heapFree / 1024)} KB${heapPct != null && heapPct < 50 ? " (low point reached)" : ""}` : "—"),
    fact("Mobile network module", t.modemOk === false ? "Not responding" : t.modemOk ? "Working" : "—"),
    fact("Software version", t.fw || "—")
  );
}

function fact(label, value) {
  const li = document.createElement("li");
  li.innerHTML = "<span></span><strong></strong>";
  li.querySelector("span").textContent = label;
  li.querySelector("strong").textContent = value;
  return li;
}

function renderTechnical(t) {
  const intervals = samples.map((s) => s.interval).filter((v) => v != null);
  $("dpTimingSummary").textContent = samples.length
    ? `Last ${samples.length} updates: interval ${secs(average(intervals))} average; arrival delay ${secs(average(samples.map((s) => s.delay)))} average, ${secs(Math.max(...samples.map((s) => s.delay)))} worst.`
    : "Waiting for updates…";
  $("dpTiming").replaceChildren(...[...samples].reverse().slice(0, 10).map((s) => {
    const li = document.createElement("li");
    li.textContent = `${clock(s.at)}  ${s.interval != null ? `+${secs(s.interval)}` : "first"}  arrived after ${secs(s.delay)}`;
    return li;
  }));

  const raw = t.raw ?? t;
  const rows = [];
  const walk = (obj, prefix) => {
    Object.entries(obj || {}).forEach(([k, v]) => {
      const key = prefix ? `${prefix}.${k}` : k;
      if (v && typeof v === "object" && !Array.isArray(v)) walk(v, key);
      else rows.push([key, Array.isArray(v) ? JSON.stringify(v) : String(v)]);
    });
  };
  walk(raw, "");
  $("dpAll").replaceChildren(...rows.flatMap(([k, v]) => {
    const dt = document.createElement("dt");
    dt.textContent = k;
    const dd = document.createElement("dd");
    dd.textContent = v;
    return [dt, dd];
  }));
  $("dpWifi").replaceChildren(...(t.wifi?.scan || []).map((o) => {
    const li = document.createElement("li");
    li.textContent = `${formatBssid(o.bssid)}  ${o.rssi} dBm  ch ${o.channel}`;
    return li;
  }));
  $("dpWifiScores").replaceChildren(...wifiResult.candidates.map((c) => {
    const li = document.createElement("li");
    li.textContent = `${c.ref.name}: distance ${c.distance.toFixed(1)} dB, ${c.common}/${c.ref.aps.length} networks heard${c.usable ? "" : " (not usable)"}`;
    return li;
  }));
  $("dpRawLive").textContent = JSON.stringify(raw, null, 2);
  $("dpRawSos").textContent = JSON.stringify(sosRaw, null, 2);
  $("dpRawZone").textContent = JSON.stringify(zoneRaw, null, 2);
}

function renderChip() {
  const t = telemetry;
  const pill = $("connPill");
  let chip = ["connecting", "Connecting"];
  if (connection.state === "signed-out") chip = ["neutral", "Signed out"];
  else if (connection.state === "denied" || connection.state === "error") chip = ["error", "No access"];
  else if (t.status === "Online") chip = ["online", "Live"];
  else if (t.status === "Stale") chip = ["stale", "Delayed"];
  else if (t.status === "Offline") chip = ["offline", "Offline"];
  pill.dataset.state = chip[0];
  $("connText").textContent = chip[1];
}

// ---------------------------------------------------------
// Start
// ---------------------------------------------------------

function start() {
  window.__appStarted = true; // see the start-up check in developer.html
  if (!APP_CONFIG.features?.developerMode) {
    $("dpBlocked").textContent = "The developer page is turned off in this build.";
    $("dpBlocked").hidden = false;
    document.querySelectorAll(".dp-card").forEach((c) => { c.hidden = true; });
    return;
  }

  if (!APP_CONFIG.USE_LIVE_DATA) $("backLink").href = "./?demo";

  service = APP_CONFIG.USE_LIVE_DATA ? liveDataService : demoDataService;

  service.onTelemetry((t) => {
    telemetry = t;
    computeWifi(t);
    best = engine.update({ ...t, wifiMatch: wifiResult.match });
    if (t.timestamp && t.timestamp !== lastTimestamp) {
      samples.push({
        at: t.timestamp,
        interval: lastTimestamp ? t.timestamp - lastTimestamp : null,
        delay: Math.max(0, now() - t.timestamp)
      });
      if (samples.length > MAX_SAMPLES) samples.shift();
      lastTimestamp = t.timestamp;
    }
    renderChip();
    render();
  });
  service.onConnection?.((c) => {
    connection = c;
    renderChip();
    render();
  });
  service.onSOS((event) => {
    sosRaw = event.raw ?? event;
    render();
  });
  service.onGeofences?.((list) => { zones = list; });
  service.onPlaces?.((list) => {
    places = list;
    if (telemetry.timestamp) computeWifi(telemetry);
    render();
  });
  service.onGeofenceAlert?.((alert) => {
    zoneRaw = alert.raw ?? alert;
    render();
  });

  if (APP_CONFIG.USE_LIVE_DATA) {
    const config = APP_CONFIG.backend?.firebase;
    if (window.firebase && config?.apiKey && !firebase.apps.length) firebase.initializeApp(config);
    liveDataService.start();
  } else {
    demoDataService.startSimulation();
  }

  // "Updated n s ago" keeps moving between updates.
  setInterval(render, 1000);
  render();
}

if (document.readyState === "loading") document.addEventListener("DOMContentLoaded", start);
else start();
