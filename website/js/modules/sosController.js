/* =========================================================
   SOS CONTROLLER
   Emergency banner, tab title and a short audible alert.
   ========================================================= */

const $ = (id) => document.getElementById(id);

const LOCATION_LABELS = {
  current: "Live GPS location",
  last_known: "Last known location",
  none: "Location unavailable"
};

function formatCallDuration(sec) {
  if (sec == null) return "";
  return sec < 60 ? `${sec} s` : `${Math.floor(sec / 60)} min ${sec % 60} s`;
}

// Firmware 1.3 reports each call step; older firmware only "completed".
function callLabel({ stage, callState, callGuardian, callDurationSec, callStarted }) {
  const who = callGuardian ? `guardian ${callGuardian}` : "guardian";
  switch (callState) {
    case "dialing":
      return `Calling ${who}…`;
    case "ringing":
      return `Ringing ${who}…`;
    case "answered":
      return `${who[0].toUpperCase()}${who.slice(1)} answered`;
    case "ended":
      return `Call answered by ${who}${callDurationSec != null ? ` (${formatCallDuration(callDurationSec)})` : ""}`;
    case "no_answer":
      return stage === "completed" ? "No guardian answered" : `No answer from ${who}`;
    case "failed":
      return `Call to ${who} failed`;
    case "unconfirmed":
      return "Call placed (answer not reported)";
    default:
      if (stage === "completed") return callStarted ? "Call started" : "Call not started";
      return null;
  }
}

export class SosController {
  constructor() {
    this.baseTitle = document.title;
    this.activeEventId = null;
    this.parts = [];
    this.place = null;
  }

  show(event = {}) {
    const banner = $("sosBanner");
    if (!banner) return;

    const { eventId, deviceName = "Guardian Beacon", timestamp = Date.now(), locationSource, smsSent, stage } = event;
    $("sosTitle").textContent = `SOS from ${deviceName}`;

    const parts = [`Triggered ${new Date(timestamp).toLocaleTimeString()}`];
    if (locationSource) parts.push(LOCATION_LABELS[locationSource] || locationSource);
    if (stage === "triggered") {
      parts.push("Device is contacting guardians");
    } else if (stage === "in_progress" || stage === "completed") {
      if (smsSent != null) parts.push(smsSent ? "SMS sent" : "SMS not sent");
      const call = callLabel(event);
      if (call) parts.push(call);
    }

    const isNewAlert = banner.hidden || (eventId && eventId !== this.activeEventId);
    if (isNewAlert) this.place = null;
    this.activeEventId = eventId || this.activeEventId;
    this.parts = parts;
    this.render();
    banner.hidden = false;
    document.title = `SOS · ${this.baseTitle}`;

    if (isNewAlert) this.chime();
    return isNewAlert;
  }

  // Place name for the alert location, resolved after the banner appears.
  setPlace(name) {
    this.place = name || null;
    if (!$("sosBanner")?.hidden) this.render();
  }

  render() {
    const parts = this.place ? [...this.parts.slice(0, 2), `Near ${this.place}`, ...this.parts.slice(2)] : this.parts;
    $("sosSub").textContent = parts.join(" · ");
  }

  hide() {
    const banner = $("sosBanner");
    if (banner) banner.hidden = true;
    this.activeEventId = null;
    this.place = null;
    document.title = this.baseTitle;
  }

  // Three short tones. Browsers may block audio until the page has been
  // interacted with (signing in counts).
  chime(frequency = 880) {
    try {
      const AudioCtx = window.AudioContext || window.webkitAudioContext;
      if (!AudioCtx) return;
      const ctx = new AudioCtx();
      [0, 0.28, 0.56].forEach((offset) => {
        const osc = ctx.createOscillator();
        const gain = ctx.createGain();
        osc.frequency.value = frequency;
        gain.gain.setValueAtTime(0.0001, ctx.currentTime + offset);
        gain.gain.exponentialRampToValueAtTime(0.2, ctx.currentTime + offset + 0.02);
        gain.gain.exponentialRampToValueAtTime(0.0001, ctx.currentTime + offset + 0.2);
        osc.connect(gain).connect(ctx.destination);
        osc.start(ctx.currentTime + offset);
        osc.stop(ctx.currentTime + offset + 0.22);
      });
      setTimeout(() => ctx.close(), 1200);
    } catch {
      // Audio is a courtesy; the banner is the alert.
    }
  }
}
