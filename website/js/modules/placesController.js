/* =========================================================
   PLACES CONTROLLER — indoor places (Wi-Fi fingerprints)
   A guardian records a place while the device is there: the dashboard
   collects the device's next Wi-Fi scans (one every 15-30 s), averages
   them into a fingerprint and stores it with the place's position (the
   device's fresh GPS fix, or a point picked on the map). Each recording is
   one reference point; a place may have several (e.g. different rooms).
   ========================================================= */

import { FP, aggregateSurvey } from "../services/wifiLocator.js";

const $ = (id) => document.getElementById(id);

export class PlacesController {
  constructor({ map, service, toast }) {
    this.map = map;
    this.service = service;
    this.toast = toast;
    this.places = [];
    this.telemetry = {};
    this.survey = null;     // { scans, lastKey, pos: "gps"|"map", lat, lng }
    this.statusKey = "";
    this.bind();
    this.renderList();
    this.renderStatus();
  }

  bind() {
    $("btnAddPlace")?.addEventListener("click", () => this.startSurvey());
    $("placeCancel")?.addEventListener("click", () => this.stopSurvey());
    $("placeForm")?.addEventListener("submit", (event) => {
      event.preventDefault();
      this.save();
    });
    document.querySelectorAll("#placePos [data-pos]").forEach((button) => {
      button.addEventListener("click", () => this.setPosMode(button.dataset.pos));
    });
    $("placeList")?.addEventListener("click", async (event) => {
      const button = event.target.closest("[data-delete]");
      if (!button) return;
      const place = this.places.find((p) => p.id === button.dataset.delete);
      if (!place || !window.confirm(`Delete this recording of "${place.name}"?`)) return;
      const ok = await this.service.deletePlace(place.id);
      this.toast(ok ? "Place recording deleted" : "Could not delete the place");
    });
  }

  setPlaces(places) {
    this.places = places;
    this.renderList();
    this.renderStatus();
  }

  updateTelemetry(t) {
    this.telemetry = t;
    if (this.survey) this.collect(t);
    this.renderStatus();
  }

  // ---------------------------------------------------------
  // Status line: what the Wi-Fi says right now
  // ---------------------------------------------------------

  renderStatus() {
    const t = this.telemetry;
    const m = t.wifiMatch;
    let text;
    let tone = "neutral";
    if (!t.timestamp) {
      text = "Waiting for the device…";
    } else if (!t.wifi) {
      text = "The device is not sending Wi-Fi scans yet (needs firmware 1.5).";
    } else if (!this.places.length) {
      text = `The device hears ${t.wifi.count ?? t.wifi.scan.length} Wi-Fi networks. Record a place to recognise it indoors.`;
    } else if (m) {
      text = `Now: ${m.exact ? "at" : "near"} ${m.place} · ${Math.round(m.confidence * 100)}% sure, ${m.common} networks match` +
        (m.by === "device" ? " (recognised by the device)" : "");
      tone = m.exact ? "ok" : "warn";
    } else {
      text = "Now: not at a recorded place (or not sure enough to say).";
    }
    if (t.wifi?.places === "unavailable" && this.places.length) {
      text += " · The device cannot read the places yet, so this page does the matching.";
    }
    const key = `${text}|${tone}`;
    if (key === this.statusKey) return;
    this.statusKey = key;
    const el = $("placeStatus");
    if (el) {
      el.textContent = text;
      el.dataset.tone = tone;
    }
  }

  renderList() {
    const list = $("placeList");
    if (!list) return;
    list.replaceChildren(...this.places.map((p) => {
      const li = document.createElement("li");
      li.className = "zone-row";
      const main = document.createElement("div");
      main.className = "zone-main";
      main.innerHTML = '<span class="zone-name"></span><span class="zone-meta"></span>';
      main.querySelector(".zone-name").textContent = p.name;
      const when = p.createdAt ? new Date(p.createdAt).toLocaleDateString([], { day: "numeric", month: "short" }) : "";
      main.querySelector(".zone-meta").textContent = `${p.aps.length} networks · ${p.samples ?? "?"} scans${when ? ` · ${when}` : ""}`;
      const del = document.createElement("button");
      del.type = "button";
      del.className = "icon-btn icon-btn-sm";
      del.dataset.delete = p.id;
      del.setAttribute("aria-label", `Delete ${p.name}`);
      del.title = "Delete this recording";
      del.innerHTML = '<svg aria-hidden="true"><use href="#i-trash" /></svg>';
      li.append(main, del);
      return li;
    }));
    list.hidden = this.places.length === 0;
    this.map?.setPlaces(this.places);
  }

  // ---------------------------------------------------------
  // Survey (recording a place)
  // ---------------------------------------------------------

  startSurvey() {
    const t = this.telemetry;
    if (!t.timestamp) {
      this.toast("The device is not connected");
      return;
    }
    if (!t.wifi) {
      this.toast("The device does not send Wi-Fi scans yet (needs firmware 1.5)");
      return;
    }
    this.survey = { scans: [], lastKey: this.scanKey(t), pos: t.gpsFix ? "gps" : "map", lat: null, lng: null };
    $("placeForm").hidden = false;
    $("btnAddPlace").hidden = true;
    $("placeName").value = "";
    this.setPosMode(this.survey.pos);
    this.renderProgress();
    $("placeName").focus({ preventScroll: true });
  }

  stopSurvey() {
    this.survey = null;
    $("placeForm").hidden = true;
    $("btnAddPlace").hidden = false;
    this.map?.endPointPick();
  }

  setPosMode(mode) {
    if (!this.survey) return;
    const t = this.telemetry;
    if (mode === "gps" && !t.gpsFix) {
      this.toast("The device has no fresh GPS position here; pick the place on the map");
      mode = "map";
    }
    this.survey.pos = mode;
    document.querySelectorAll("#placePos [data-pos]").forEach((b) => {
      const on = b.dataset.pos === mode;
      b.classList.toggle("is-active", on);
      b.setAttribute("aria-checked", String(on));
    });
    if (mode === "map") {
      const start = this.survey.lat != null
        ? { lat: this.survey.lat, lng: this.survey.lng }
        : t.lat != null ? { lat: t.lat, lng: t.lng } : this.map.getCenter();
      this.survey.lat = start.lat;
      this.survey.lng = start.lng;
      this.map?.startPointPick(start, (lat, lng) => {
        this.survey.lat = lat;
        this.survey.lng = lng;
      });
      $("placePosHint").textContent = "Drag the pin (or click the map) to where the place is.";
    } else {
      this.map?.endPointPick();
      $("placePosHint").textContent = `Uses the device's GPS position (±${t.accuracyM ?? "?"} m). Record outdoors-near places this way; indoors, pick on the map.`;
    }
  }

  scanKey(t) {
    return (t.wifi?.scan || []).map((o) => `${o.bssid}${o.rssi}`).join(",");
  }

  // A new scan arrives every 15-30 s; each different scan is one sample.
  collect(t) {
    const key = this.scanKey(t);
    if (!key || key === this.survey.lastKey) return;
    this.survey.lastKey = key;
    this.survey.scans.push(t.wifi.scan);
    this.renderProgress();
  }

  renderProgress() {
    const n = this.survey.scans.length;
    const target = FP.surveyScans;
    $("placeProgress").style.width = `${Math.min(100, (n / target) * 100)}%`;
    const agg = n ? aggregateSurvey(this.survey.scans) : { aps: [] };
    const ready = n >= FP.minSurveyScans && agg.aps.length >= FP.minCommon;
    $("placeProgressText").textContent = n === 0
      ? "Listening… waiting for the first Wi-Fi scan (up to 20 s)."
      : ready
        ? `Ready: ${n} scans, ${agg.aps.length} steady networks.${n < target ? " One more scan makes it more reliable." : ""}`
        : `Listening… ${n} of ${target} scans (${agg.aps.length} steady networks so far). Keep the device here.`;
    $("placeSave").disabled = !ready;
  }

  async save() {
    const s = this.survey;
    if (!s) return;
    const t = this.telemetry;
    const name = $("placeName").value.trim() || "Place";
    const lat = s.pos === "gps" ? t.lat : s.lat;
    const lng = s.pos === "gps" ? t.lng : s.lng;
    if (lat == null || lng == null) {
      this.toast("Choose where the place is");
      return;
    }
    const agg = aggregateSurvey(s.scans);
    $("placeSave").disabled = true;
    const ok = await this.service.savePlace({
      name,
      lat,
      lng,
      radiusM: 15,
      samples: s.scans.length,
      apsText: agg.text
    });
    if (ok) {
      this.toast(`Place "${name}" recorded (${agg.aps.length} networks)`);
      this.stopSurvey();
    } else {
      $("placeSave").disabled = false;
      this.toast("Could not save the place. Check your connection and sign-in.");
    }
  }
}
