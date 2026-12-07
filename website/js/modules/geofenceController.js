/* =========================================================
   GEOFENCE CONTROLLER
   "Safe zones" panel: zone list and editor, inside/outside status, the
   exit alert banner and recent zone events.

   A zone is a circle (drag the centre, resize with the edge handle or the
   slider) or a custom polygon (click the map to add corners, drag corners
   in any direction, drag a mid-edge pin to insert one, click a corner to
   remove it).

   The device (firmware 1.3+) is the source of truth: it checks every fix,
   SMSes the guardian and reports `live.geofence`. When the device does not
   report a state (older firmware, or rules that stop it reading the zones)
   the dashboard checks the zones itself while it is open, using the same
   margin and confirmation rules, and says so in the status line.
   ========================================================= */

import { geocodeService } from "../services/geocodeService.js";
import {
  MAX_POLYGON_POINTS,
  centroid,
  circleAround,
  formatArea,
  formatDistance,
  polygonAreaM2,
  polygonSelfIntersects,
  squareAround,
  zoneExcessM
} from "../services/geometry.js";
import { ZONE_RADIUS_MAX_M, ZONE_RADIUS_MIN_M } from "./mapController.js";

const $ = (id) => document.getElementById(id);

const EXIT_MARGIN_M = 20;          // GEOFENCE_EXIT_MARGIN_M in firmware
const EXIT_CONFIRM_UPDATES = 2;    // GEOFENCE_EXIT_CONFIRM_FIXES
const DEFAULT_RADIUS_M = 200;
const NAME_PLACEHOLDER = "Home, School…";

function formatClock(ts) {
  return ts ? new Date(ts).toLocaleTimeString([], { hour: "2-digit", minute: "2-digit" }) : "—";
}

function zoneSummary(zone) {
  if (zone.type === "polygon") {
    return `${zone.points.length} corners · ${formatArea(polygonAreaM2(zone.points))}`;
  }
  return `${formatDistance(zone.radiusM)} radius`;
}

function draftCenter(draft) {
  return draft.type === "polygon" ? centroid(draft.points) : { lat: draft.lat, lng: draft.lng };
}

export class GeofenceController {
  constructor({ map, service, live, toast, notify, chime }) {
    this.map = map;
    this.service = service;
    this.live = live;
    this.toast = toast;
    this.notify = notify;
    this.chime = chime;

    this.zones = [];
    this.zonesKey = "";
    this.telemetry = {};
    this.local = { state: "unknown", outsideCount: 0, lastTimestamp: null };
    this.statusKey = "";
    this.alert = null;
    this.draft = null;     // { id, enabled, type, lat, lng, radiusM, points }

    this.bind();
    this.renderList();
    this.renderStatus();
  }

  bind() {
    $("btnAddZone")?.addEventListener("click", () => this.openEditor());
    $("zoneCancel")?.addEventListener("click", () => this.closeEditor());
    $("zoneForm")?.addEventListener("submit", (event) => {
      event.preventDefault();
      this.saveDraft();
    });

    document.querySelectorAll("#zoneShape [data-shape]").forEach((button) => {
      button.addEventListener("click", () => this.setShape(button.dataset.shape));
    });

    $("zoneRadius")?.addEventListener("input", (event) => {
      if (this.draft?.type !== "circle") return;
      this.applyDraft({ ...this.draft, radiusM: Number(event.target.value) }, { fromSlider: true });
    });

    $("zoneUseDevice")?.addEventListener("click", () => {
      const { lat, lng } = this.telemetry;
      if (lat == null || lng == null) {
        this.toast("No device location received yet");
        return;
      }
      if (this.draft.type === "polygon") {
        // Move the whole shape so its centre sits on the device.
        const c = centroid(this.draft.points);
        const points = this.draft.points.map(([pLat, pLng]) => [pLat + lat - c.lat, pLng + lng - c.lng]);
        this.applyDraft({ ...this.draft, points });
      } else {
        this.applyDraft({ ...this.draft, lat, lng });
      }
      this.map?.fitZoneDraft();
    });

    $("zoneUndo")?.addEventListener("click", () => {
      if (this.draft?.type === "polygon" && this.draft.points.length) {
        this.applyDraft({ ...this.draft, points: this.draft.points.slice(0, -1) });
      }
    });
    $("zoneClear")?.addEventListener("click", () => {
      if (this.draft?.type === "polygon") this.applyDraft({ ...this.draft, points: [] });
    });

    $("zoneList")?.addEventListener("click", (event) => {
      const row = event.target.closest("[data-zone-id]");
      if (!row) return;
      const zone = this.zones.find((z) => z.id === row.dataset.zoneId);
      if (!zone) return;
      const action = event.target.closest("[data-action]")?.dataset.action;
      if (action === "delete") this.deleteZone(zone);
      else if (action === "edit") this.openEditor(zone);
    });
    $("zoneList")?.addEventListener("change", async (event) => {
      const input = event.target.closest("input[data-zone-toggle]");
      if (!input) return;
      const ok = await this.service.setGeofenceEnabled(input.dataset.zoneToggle, input.checked);
      if (!ok) {
        input.checked = !input.checked;
        this.toast("Could not update the zone. Check your connection and sign-in.");
      }
    });

    $("zoneLocate")?.addEventListener("click", () => {
      if (this.alert?.lat != null) this.map?.focusPoint(this.alert.lat, this.alert.lng);
      else this.map?.centerOnLive();
    });
    $("zoneAck")?.addEventListener("click", () => this.acknowledge());
  }

  // ---------------------------------------------------------
  // Data in
  // ---------------------------------------------------------

  setZones(zones) {
    const key = JSON.stringify(zones);
    if (key === this.zonesKey) return;
    this.zonesKey = key;
    this.zones = zones;
    // New zones: start the dashboard check afresh (no alert for the first verdict).
    this.local = { state: "unknown", outsideCount: 0, lastTimestamp: null };
    this.evaluateLocal();
    this.renderList();
    this.renderMap();
    this.renderStatus();
  }

  updateTelemetry(telemetry) {
    this.telemetry = telemetry;
    this.evaluateLocal();
    this.renderStatus();
    this.renderMap();
  }

  setEvents(events) {
    const list = $("zoneEvents");
    if (!list) return;
    const key = JSON.stringify(events.map((e) => e.key));
    if (list.dataset.key === key) return;
    list.dataset.key = key;

    const frag = document.createDocumentFragment();
    events.forEach((e) => {
      const li = document.createElement("li");
      li.dataset.type = e.type;
      const when = e.timestamp ? e.timestamp - (e.detectedAgoSec || 0) * 1000 : null;
      li.textContent = `${formatClock(when)} · ${e.type === "exit" ? "Left" : "Returned to"} ${e.zone}`;
      frag.appendChild(li);
    });
    list.replaceChildren(frag);
    list.hidden = events.length === 0;
  }

  // ---------------------------------------------------------
  // Status (device-reported, or checked here)
  // ---------------------------------------------------------

  deviceReportsState() {
    const s = this.telemetry.geofence?.state;
    return s === "inside" || s === "outside" || s === "unknown" || s === "none";
  }

  enabledZones() {
    return this.zones.filter((z) => z.enabled);
  }

  nearestZone(lat, lng) {
    let best = null;
    this.enabledZones().forEach((zone) => {
      const excess = zoneExcessM(zone, lat, lng);
      if (!best || excess < best.excess) best = { zone, excess };
    });
    return best;
  }

  evaluateLocal() {
    const t = this.telemetry;
    if (this.deviceReportsState() || !this.enabledZones().length) return;
    if (!t.gpsFix || t.lat == null || t.timestamp == null || t.timestamp === this.local.lastTimestamp) return;
    this.local.lastTimestamp = t.timestamp;

    const nearest = this.nearestZone(t.lat, t.lng);
    const margin = EXIT_MARGIN_M + (t.hdop > 0 ? t.hdop * 5 : 15);
    const previous = this.local.state;
    this.local.zone = nearest.zone.name;
    this.local.distanceM = nearest.excess;

    if (nearest.excess <= 0) {
      this.local.outsideCount = 0;
      this.local.state = "inside";
    } else if (nearest.excess > margin) {
      this.local.outsideCount += 1;
      if (this.local.outsideCount >= EXIT_CONFIRM_UPDATES && previous !== "outside") {
        this.local.state = "outside";
        if (previous === "inside") {
          this.showAlert({
            source: "dashboard",
            eventId: `local-${t.timestamp}`,
            deviceName: t.name,
            zone: nearest.zone.name,
            distanceM: nearest.excess,
            timestamp: t.timestamp,
            lat: t.lat,
            lng: t.lng
          });
        }
      }
    } else {
      this.local.outsideCount = 0;
    }
  }

  currentStatus() {
    if (!this.enabledZones().length) {
      return { state: "none", local: false };
    }
    if (this.deviceReportsState()) {
      const g = this.telemetry.geofence;
      return { state: g.state === "none" ? "unknown" : g.state, zone: g.zone, distanceM: g.distanceM, local: false };
    }
    return {
      state: this.local.state,
      zone: this.local.zone,
      distanceM: this.local.distanceM,
      local: true,
      deviceBlocked: this.telemetry.geofence?.state === "unavailable"
    };
  }

  renderStatus() {
    const status = this.currentStatus();
    let text;
    let tone = "neutral";

    if (!this.zones.length) {
      text = "No safe zones yet. Add one to be alerted when the device leaves it.";
    } else if (status.state === "none") {
      text = "All safe zones are turned off.";
    } else if (status.state === "inside") {
      text = `Inside ${status.zone || "a safe zone"}`;
      tone = "ok";
    } else if (status.state === "outside") {
      text = `Outside all safe zones${status.zone ? ` · ${formatDistance(status.distanceM)} from ${status.zone}` : ""}`;
      tone = "warn";
    } else {
      text = "Waiting for a GPS fix to check the zones";
    }

    if (status.local && this.enabledZones().length) {
      text += status.deviceBlocked
        ? " · checked by this dashboard (the device cannot read the zones; see USER_GUIDE.md)"
        : " · checked by this dashboard while it is open";
    }

    const key = `${text}|${tone}`;
    if (key === this.statusKey) return;
    this.statusKey = key;
    const el = $("zoneStatus");
    if (el) {
      el.textContent = text;
      el.dataset.tone = tone;
    }
  }

  renderMap() {
    this.map?.setZones(this.zones, { outside: this.currentStatus().state === "outside", editingId: this.draft?.id });
  }

  renderList() {
    const list = $("zoneList");
    if (!list) return;
    const frag = document.createDocumentFragment();

    this.zones.forEach((zone) => {
      const li = document.createElement("li");
      li.className = "zone-row";
      li.dataset.zoneId = zone.id;
      if (!zone.enabled) li.classList.add("is-off");

      const main = document.createElement("button");
      main.type = "button";
      main.className = "zone-main";
      main.dataset.action = "edit";
      main.title = "Edit zone";
      const name = document.createElement("span");
      name.className = "zone-name";
      name.textContent = zone.name;
      const meta = document.createElement("span");
      meta.className = "zone-meta";
      meta.textContent = zoneSummary(zone);
      main.append(name, meta);

      const toggle = document.createElement("label");
      toggle.className = "switch";
      toggle.title = zone.enabled ? "Turn off" : "Turn on";
      const input = document.createElement("input");
      input.type = "checkbox";
      input.checked = zone.enabled;
      input.dataset.zoneToggle = zone.id;
      input.setAttribute("aria-label", `Alerts for ${zone.name}`);
      const track = document.createElement("span");
      track.className = "switch-track";
      toggle.append(input, track);

      const del = document.createElement("button");
      del.type = "button";
      del.className = "icon-btn icon-btn-sm";
      del.dataset.action = "delete";
      del.setAttribute("aria-label", `Delete ${zone.name}`);
      del.title = "Delete zone";
      del.innerHTML = '<svg aria-hidden="true"><use href="#i-trash" /></svg>';

      li.append(main, toggle, del);
      frag.appendChild(li);
    });

    list.replaceChildren(frag);
    list.hidden = this.zones.length === 0;
  }

  // ---------------------------------------------------------
  // Editor
  // ---------------------------------------------------------

  openEditor(zone = null) {
    if (!this.map) {
      this.toast("The map is not available");
      return;
    }
    const t = this.telemetry;
    const start = t.lat != null ? { lat: t.lat, lng: t.lng } : this.map.getCenter();

    this.draft = zone
      ? {
        id: zone.id,
        enabled: zone.enabled,
        type: zone.type,
        lat: zone.lat,
        lng: zone.lng,
        radiusM: zone.radiusM || DEFAULT_RADIUS_M,
        points: zone.points ? zone.points.map((p) => [...p]) : []
      }
      : { id: null, enabled: true, type: "circle", ...start, radiusM: DEFAULT_RADIUS_M, points: [] };

    $("zoneForm").hidden = false;
    $("btnAddZone").hidden = true;
    $("zoneName").value = zone?.name || "";
    $("zoneSave").textContent = zone ? "Save changes" : "Save zone";
    this.lastSuggestKey = "";

    this.map.startZoneDraft(this.draft, (draft) => this.applyDraft(draft));
    this.map.onZoneDraftResize((r) => this.showRadius(r));
    this.applyDraft(this.draft, { redraw: false });
    this.renderMap();
    $("zoneName").focus({ preventScroll: true });
  }

  // Circle <-> custom shape, keeping roughly the same area on the map.
  setShape(type) {
    if (!this.draft || this.draft.type === type) return;
    if (type === "polygon") {
      const points = this.draft.points.length >= 3
        ? this.draft.points
        : squareAround(this.draft.lat, this.draft.lng, this.draft.radiusM * 0.89); // same area as the circle
      this.applyDraft({ ...this.draft, type, points });
    } else {
      const circle = this.draft.points.length >= 3 ? circleAround(this.draft.points) : this.draft;
      const radiusM = Math.min(ZONE_RADIUS_MAX_M, Math.max(ZONE_RADIUS_MIN_M, Math.round(circle.radiusM)));
      this.applyDraft({ ...this.draft, type, lat: circle.lat, lng: circle.lng, radiusM });
    }
    this.map?.fitZoneDraft();
  }

  // Single place where the draft changes: form, map and hints follow it.
  applyDraft(draft, { redraw = true, fromSlider = false } = {}) {
    this.draft = draft;
    if (redraw) this.map?.updateZoneDraft(draft);

    const polygon = draft.type === "polygon";
    document.querySelectorAll("#zoneShape [data-shape]").forEach((button) => {
      const active = button.dataset.shape === draft.type;
      button.setAttribute("aria-checked", String(active));
      button.classList.toggle("is-active", active);
    });
    $("zoneRadiusField").hidden = polygon;
    $("zonePolyTools").hidden = !polygon;
    if (!fromSlider && !polygon) $("zoneRadius").value = String(draft.radiusM);
    this.showRadius(draft.radiusM);

    const n = draft.points.length;
    $("zoneFormHint").textContent = polygon
      ? n < 3
        ? `Click the map to add corners (${n} of at least 3).`
        : polygonSelfIntersects(draft.points)
          ? "The edges cross each other. Drag a corner so the outline does not cross itself."
          : `${n} corners · ${formatArea(polygonAreaM2(draft.points))}. Drag corners to reshape, drag a small dot to add a corner, click a corner to remove it.`
      : "Drag the pin to move the circle and the white handle (or the slider) to resize it. Clicking the map moves it too.";
    $("zoneFormHint").dataset.tone = polygon && n >= 3 && polygonSelfIntersects(draft.points) ? "warn" : "";
    $("zoneUndo").disabled = n === 0;
    $("zoneClear").disabled = n === 0;

    if (!polygon || n >= 3) this.suggestName(draftCenter(draft));
  }

  showRadius(radiusM) {
    $("zoneRadiusOut").textContent = formatDistance(radiusM);
    if (this.draft?.type === "circle") {
      this.draft.radiusM = radiusM;
      $("zoneRadius").value = String(radiusM);
    }
  }

  // The place name becomes the placeholder, so an empty name still saves
  // as something recognisable.
  suggestName({ lat, lng }) {
    const key = `${lat.toFixed(4)},${lng.toFixed(4)}`;
    if (key === this.lastSuggestKey) return;
    this.lastSuggestKey = key;
    const input = $("zoneName");
    input.placeholder = NAME_PLACEHOLDER;
    geocodeService.placeName(lat, lng).then((name) => {
      if (name && this.draft && this.lastSuggestKey === key) {
        input.placeholder = name.split(",")[0].slice(0, 24);
      }
    });
  }

  closeEditor() {
    this.draft = null;
    $("zoneForm").hidden = true;
    $("btnAddZone").hidden = false;
    this.map?.endZoneDraft();
    this.renderMap();
  }

  validateDraft() {
    if (this.draft.type !== "polygon") return null;
    const points = this.draft.points;
    if (points.length < 3) return "A custom shape needs at least 3 corners. Click the map to add them.";
    if (points.length > MAX_POLYGON_POINTS) return `A custom shape can have at most ${MAX_POLYGON_POINTS} corners.`;
    if (polygonSelfIntersects(points)) return "The edges cross each other. Drag a corner so the outline does not cross itself.";
    return null;
  }

  async saveDraft() {
    if (!this.draft) return;
    const problem = this.validateDraft();
    if (problem) {
      this.toast(problem);
      return;
    }
    const input = $("zoneName");
    const placeholder = input.placeholder === NAME_PLACEHOLDER ? "" : input.placeholder;
    const name = (input.value.trim() || placeholder || "Safe zone").slice(0, 24);
    const button = $("zoneSave");
    button.disabled = true;
    const ok = await this.service.saveGeofence({ ...this.draft, name });
    button.disabled = false;
    if (ok) {
      this.toast(this.draft.id ? "Safe zone updated" : `Safe zone "${name}" added`);
      this.closeEditor();
    } else {
      this.toast("Could not save the zone. Check your connection and sign-in.");
    }
  }

  async deleteZone(zone) {
    if (!window.confirm(`Delete safe zone "${zone.name}"?`)) return;
    const ok = await this.service.deleteGeofence(zone.id);
    this.toast(ok ? "Safe zone deleted" : "Could not delete the zone");
    if (ok && this.draft?.id === zone.id) this.closeEditor();
  }

  // ---------------------------------------------------------
  // Alert banner
  // ---------------------------------------------------------

  showAlert(alert) {
    const banner = $("zoneBanner");
    if (!banner) return;
    const isNew = banner.hidden || alert.eventId !== this.alert?.eventId;
    this.alert = alert;

    $("zoneBannerTitle").textContent = alert.returned
      ? `${alert.deviceName || "Device"} is back in ${alert.zone}`
      : `${alert.deviceName || "Device"} left ${alert.zone}`;

    const left = alert.timestamp - (alert.detectedAgoSec || 0) * 1000;
    const parts = [`Left ${formatClock(left)}`];
    if (alert.distanceM != null && !alert.returned) parts.push(`${formatDistance(alert.distanceM)} outside`);
    if (alert.returned) parts.push(`returned ${formatClock(alert.returnedAt)}`);
    if (alert.detectedAgoSec > 30) parts.push("reported when the device was back on Wi-Fi");
    parts.push(alert.source === "device" ? "the device also sent an SMS" : "detected by this dashboard");
    $("zoneBannerSub").textContent = parts.join(" · ");
    banner.hidden = false;

    if (alert.lat != null && !alert.returned) {
      geocodeService.placeName(alert.lat, alert.lng).then((name) => {
        if (name && this.alert === alert) {
          $("zoneBannerSub").textContent = [parts[0], `near ${name}`, ...parts.slice(1)].join(" · ");
        }
      });
    }

    if (isNew && !alert.returned) {
      this.chime(660);
      this.notify(`${alert.deviceName || "Device"} left ${alert.zone}`, parts.join(" · "), "geofence");
    }
  }

  hideAlert() {
    this.alert = null;
    const banner = $("zoneBanner");
    if (banner) banner.hidden = true;
  }

  async acknowledge() {
    if (this.live && this.alert?.source === "device") {
      const ok = await this.service.acknowledgeGeofenceAlert();
      if (!ok) {
        this.toast("Could not dismiss the alert. Check your connection and sign-in.");
        return;
      }
    }
    this.hideAlert();
  }
}
