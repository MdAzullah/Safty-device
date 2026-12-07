/* =========================================================
   MAP CONTROLLER
   Leaflet map with themed CARTO basemaps, the device marker
   (live / stale / SOS), the guardian's own marker, the location trail
   (last 24 h, or one chosen day) and safe zones (circles and polygons,
   with an editable draft while a zone is edited). The trail is updated
   incrementally: only new points are added.
   ========================================================= */

import { APP_CONFIG } from "../config.js";
import { MAX_POLYGON_POINTS, formatDistance } from "../services/geometry.js";

export const ZONE_RADIUS_MIN_M = 25;
export const ZONE_RADIUS_MAX_M = 5000;

const cssVar = (name) =>
  getComputedStyle(document.documentElement).getPropertyValue(name).trim();

function escapeHtml(text) {
  return String(text).replace(/[&<>"']/g, (c) => ({
    "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;", "'": "&#39;"
  })[c]);
}

export class MapController {
  constructor(elementId) {
    const mapElement = document.getElementById(elementId);

    if (!window.L) {
      if (mapElement) {
        mapElement.innerHTML =
          '<p class="map-error">The map could not load. Check your internet connection and refresh.</p>';
      }
      throw new Error("Leaflet was not loaded; cannot initialize map.");
    }

    this.map = L.map(elementId, {
      zoomControl: false,
      worldCopyJump: true,
      minZoom: 3,
      maxZoom: 20,
      zoomSnap: 0.5,
      zoomDelta: 0.5,
      wheelPxPerZoomLevel: 90
    }).setView(APP_CONFIG.map.defaultCenter, APP_CONFIG.map.defaultZoom);

    L.control.zoom({ position: "bottomright" }).addTo(this.map);
    L.control.scale({ metric: true, imperial: false, position: "bottomright" }).addTo(this.map);

    this.theme = document.documentElement.getAttribute("data-theme") || "light";
    this.createTileLayer();

    this.liveMarker = L.marker(APP_CONFIG.map.defaultCenter, {
      icon: L.divIcon({
        className: "dev-marker-wrap",
        html: '<div class="dev-marker"><span class="dev-pulse"></span><span class="dev-dot"></span></div>',
        iconSize: [22, 22],
        iconAnchor: [11, 11]
      }),
      zIndexOffset: 1000,
      keyboard: false
    });
    this.liveMarker.bindTooltip("Device", { direction: "top", offset: [0, -12] });

    // Estimated accuracy around the device (like a phone's blue circle).
    this.accuracyCircle = L.circle(APP_CONFIG.map.defaultCenter, {
      radius: 1,
      color: cssVar("--device"),
      weight: 1,
      opacity: 0.5,
      fillColor: cssVar("--device"),
      fillOpacity: 0.12,
      interactive: false
    });
    this.glide = null;
    this.hasLiveLocation = false;
    this.liveKey = "";

    this.parentMarker = null;

    this.trailLine = L.polyline([], {
      color: cssVar("--trail"),
      weight: 3,
      opacity: 0.8,
      lineCap: "round",
      lineJoin: "round",
      interactive: false
    }).addTo(this.map);

    this.historyLayer = L.layerGroup().addTo(this.map);
    this.historyDots = new Map();
    this.dotRenderer = L.canvas({ padding: 0.5 });
    this.highlight = null;

    this.zoneLayer = L.layerGroup().addTo(this.map);
    this.placeLayer = L.layerGroup().addTo(this.map);
    this.pointPick = null;
    this.zoneArgs = null;
    this.zoneDraft = null;

    if (window.ResizeObserver && mapElement) {
      new ResizeObserver(() => this.map.invalidateSize()).observe(mapElement);
    }
  }

  createTileLayer() {
    if (this.tileLayer) this.map.removeLayer(this.tileLayer);

    const url = this.theme === "dark" ? APP_CONFIG.map.tileUrlDark : APP_CONFIG.map.tileUrlLight;
    this.tileLayer = L.tileLayer(url, {
      attribution: APP_CONFIG.map.tileAttribution,
      subdomains: APP_CONFIG.map.subdomains?.length ? APP_CONFIG.map.subdomains : "abc",
      maxZoom: 20,
      maxNativeZoom: 19,
      detectRetina: false
    }).addTo(this.map);
    this.tileLayer.bringToBack();
  }

  setTheme(theme) {
    if (theme === this.theme) return;
    this.theme = theme;
    this.createTileLayer();
    const trail = cssVar("--trail");
    this.trailLine.setStyle({ color: trail });
    this.accuracyCircle.setStyle({ color: cssVar("--device"), fillColor: cssVar("--device") });
    this.historyDots.forEach((dot) => dot.setStyle({ color: trail, fillColor: cssVar("--surface") }));
    if (this.zoneArgs) this.setZones(...this.zoneArgs);
    if (this.zoneDraft?.draft) this.updateZoneDraft(this.zoneDraft.draft);
  }

  isValidLocation(lat, lng) {
    return lat != null && lng != null &&
      Number.isFinite(Number(lat)) && Number.isFinite(Number(lng)) &&
      Number(lat) >= -90 && Number(lat) <= 90 &&
      Number(lng) >= -180 && Number(lng) <= 180;
  }

  // state: "live" | "stale" | "sos". Does nothing when nothing changed.
  // state: "live" (measured now), "stale" (last known), "sos".
  // accuracyM draws the accuracy circle (hidden when unknown or stale).
  setLive(lat, lng, { pan = false, state = "live", accuracyM = null } = {}) {
    if (!this.isValidLocation(lat, lng)) return;

    const key = `${lat},${lng},${state},${accuracyM}`;
    if (key === this.liveKey && !pan) return;
    this.liveKey = key;

    const location = L.latLng(Number(lat), Number(lng));

    if (!this.hasLiveLocation) {
      this.hasLiveLocation = true;
      this.liveMarker.setLatLng(location).addTo(this.map);
      // First real position: bring the device into view.
      this.map.setView(location, APP_CONFIG.map.defaultZoom || 16, { animate: false });
    } else {
      this.glideTo(location);
      if (pan) this.map.panTo(location, { animate: true, duration: 0.6 });
    }

    // Measured positions only: a last-known point has no current accuracy.
    if (accuracyM != null && accuracyM > 0 && state !== "stale") {
      this.accuracyCircle.setRadius(accuracyM);
      if (!this.map.hasLayer(this.accuracyCircle)) this.accuracyCircle.setLatLng(location).addTo(this.map);
    } else {
      this.accuracyCircle.remove();
    }

    const el = this.liveMarker.getElement();
    if (el) {
      el.classList.toggle("is-stale", state === "stale");
      el.classList.toggle("is-sos", state === "sos");
      el.classList.toggle("is-wifi", state === "wifi");
    }
    this.liveState = state;
    this.updateLiveTooltip();
  }

  // Moves the marker (and circle) smoothly to a new position over ~0.8 s,
  // so 1-2 s updates look continuous. Jumps over 500 m are not animated.
  glideTo(target) {
    const from = this.liveMarker.getLatLng();
    if (this.glide) cancelAnimationFrame(this.glide);
    const reduced = window.matchMedia?.("(prefers-reduced-motion: reduce)").matches;
    if (reduced || from.distanceTo(target) > 500 || from.equals(target)) {
      this.liveMarker.setLatLng(target);
      this.accuracyCircle.setLatLng(target);
      return;
    }
    const start = performance.now();
    const duration = 800;
    const step = (now) => {
      const t = Math.min(1, (now - start) / duration);
      const e = t * (2 - t); // ease-out
      const pos = L.latLng(from.lat + (target.lat - from.lat) * e, from.lng + (target.lng - from.lng) * e);
      this.liveMarker.setLatLng(pos);
      this.accuracyCircle.setLatLng(pos);
      this.glide = t < 1 ? requestAnimationFrame(step) : null;
    };
    this.glide = requestAnimationFrame(step);
  }

  setWifiLabel(text) {
    this.wifiLabel = text;
    this.updateLiveTooltip();
  }

  // Recorded indoor places (Wi-Fi reference points).
  setPlaces(places) {
    this.placeLayer.clearLayers();
    (places || []).forEach((p) => {
      L.circleMarker([p.lat, p.lng], {
        radius: 5,
        weight: 2,
        color: cssVar("--text-2"),
        fillColor: cssVar("--surface"),
        fillOpacity: 1,
        dashArray: "2 2"
      })
        .bindTooltip(`${escapeHtml(p.name)} (Wi-Fi place)`, { direction: "top", offset: [0, -4] })
        .addTo(this.placeLayer);
    });
  }

  // A draggable pin to choose a position; map clicks move it too.
  startPointPick({ lat, lng }, onMove) {
    this.endPointPick();
    const pin = L.marker([lat, lng], {
      draggable: true,
      icon: L.divIcon({ className: "zone-handle-wrap", html: '<div class="zone-pin"></div>', iconSize: [18, 18], iconAnchor: [9, 9] }),
      zIndexOffset: 1200
    }).bindTooltip("Drag to the place", { direction: "top", offset: [0, -10] }).addTo(this.map);
    const move = (ll) => {
      pin.setLatLng(ll);
      onMove(ll.lat, ll.lng);
    };
    pin.on("dragend", (e) => move(e.target.getLatLng()));
    const onClick = (e) => move(e.latlng);
    this.map.on("click", onClick);
    this.map.getContainer().classList.add("is-placing");
    this.pointPick = { pin, onClick };
    this.map.setView([lat, lng], Math.max(this.map.getZoom(), 18));
  }

  endPointPick() {
    if (!this.pointPick) return;
    this.map.off("click", this.pointPick.onClick);
    this.pointPick.pin.remove();
    this.map.getContainer().classList.remove("is-placing");
    this.pointPick = null;
  }

  // Place name shown in the device tooltip.
  setLivePlace(name) {
    this.livePlace = name || null;
    this.updateLiveTooltip();
  }

  updateLiveTooltip() {
    const state = this.liveState;
    const label = state === "sos" ? "Device · SOS"
      : state === "stale" ? "Device · last known location"
        : state === "wifi" ? `Device · ${this.wifiLabel || "Wi-Fi estimate"}`
          : "Device";
    this.liveMarker.setTooltipContent(
      this.livePlace ? `${escapeHtml(label)}<br>${escapeHtml(this.livePlace)}` : escapeHtml(label)
    );
  }

  getCenter() {
    const c = this.map.getCenter();
    return { lat: c.lat, lng: c.lng };
  }

  focusPoint(lat, lng) {
    if (!this.isValidLocation(lat, lng)) return;
    this.map.setView([Number(lat), Number(lng)], Math.max(this.map.getZoom(), APP_CONFIG.map.defaultZoom || 16), {
      animate: true
    });
  }

  // ---------------------------------------------------------
  // Safe zones
  // ---------------------------------------------------------

  // Enabled zones are green, or amber while the device is outside all of
  // them; turned-off zones are dashed grey. The zone being edited is drawn
  // by the draft instead.
  setZones(zones, { outside = false, editingId = null } = {}) {
    this.zoneArgs = [zones, { outside, editingId }];
    this.zoneLayer.clearLayers();
    const on = cssVar(outside ? "--warn" : "--ok");
    const off = cssVar("--text-3");

    (zones || []).forEach((zone) => {
      if (zone.id === editingId) return;
      const style = {
        color: zone.enabled ? on : off,
        weight: 2,
        opacity: zone.enabled ? 0.85 : 0.6,
        dashArray: zone.enabled ? null : "4 6",
        fillColor: zone.enabled ? on : off,
        fillOpacity: zone.enabled ? 0.08 : 0.03,
        interactive: true
      };
      const shape = zone.type === "polygon"
        ? L.polygon(zone.points, style)
        : L.circle([zone.lat, zone.lng], { ...style, radius: zone.radiusM });
      shape
        .bindTooltip(`${escapeHtml(zone.name)}${zone.enabled ? "" : " (off)"}`, { direction: "top", sticky: true })
        .addTo(this.zoneLayer);
    });
  }

  // Editable draft of one zone.
  //   circle:  { type: "circle", lat, lng, radiusM }  centre pin + edge handle
  //   polygon: { type: "polygon", points: [[lat, lng], ...] }  corner pins,
  //            mid-edge pins to insert a corner, click a corner to remove it
  // Map clicks move the circle / add a polygon corner. onChange(draft) is
  // called after every finished edit; the owner redraws with updateZoneDraft.
  startZoneDraft(draft, onChange) {
    this.endZoneDraft();
    this.zoneDraft = { layer: L.layerGroup().addTo(this.map), onChange, draft: null, lastDragEnd: 0 };
    this.zoneDraft.onClick = (event) => this.onDraftMapClick(event.latlng);
    this.map.on("click", this.zoneDraft.onClick);
    this.map.getContainer().classList.add("is-placing");
    this.updateZoneDraft(draft);
    this.fitZoneDraft();
  }

  fitZoneDraft() {
    const bounds = this.zoneDraft?.shape?.getBounds?.();
    if (bounds?.isValid()) this.map.fitBounds(bounds, { padding: [40, 40], maxZoom: 17 });
  }

  updateZoneDraft(draft) {
    if (!this.zoneDraft) return;
    this.zoneDraft.draft = draft;
    this.zoneDraft.layer.clearLayers();
    this.zoneDraft.shape = null;
    if (draft.type === "polygon") this.drawPolygonDraft(draft);
    else this.drawCircleDraft(draft);
  }

  emitDraft(draft) {
    this.zoneDraft.onChange(draft);
  }

  onDraftMapClick(latlng) {
    const draft = this.zoneDraft?.draft;
    if (!draft) return;
    if (draft.type === "polygon") {
      if (draft.points.length >= MAX_POLYGON_POINTS) return;
      this.emitDraft({ ...draft, points: [...draft.points, [latlng.lat, latlng.lng]] });
    } else {
      this.emitDraft({ ...draft, lat: latlng.lat, lng: latlng.lng });
    }
  }

  draftStyle() {
    const accent = cssVar("--accent");
    return { color: accent, weight: 2, dashArray: "6 5", fillColor: accent, fillOpacity: 0.1, interactive: false };
  }

  draftHandle(latlng, className, size, tooltip) {
    const marker = L.marker(latlng, {
      draggable: true,
      icon: L.divIcon({ className: "zone-handle-wrap", html: `<div class="${className}"></div>`, iconSize: [size, size], iconAnchor: [size / 2, size / 2] }),
      zIndexOffset: 1200,
      keyboard: false
    });
    if (tooltip) marker.bindTooltip(tooltip, { direction: "top", offset: [0, -size / 2] });
    marker.on("dragend", () => { this.zoneDraft.lastDragEnd = Date.now(); });
    return marker.addTo(this.zoneDraft.layer);
  }

  // Leaflet can report a click at the end of a drag; ignore it.
  justDragged() {
    return Date.now() - this.zoneDraft.lastDragEnd < 350;
  }

  drawCircleDraft(draft) {
    const center = L.latLng(draft.lat, draft.lng);
    const circle = L.circle(center, { ...this.draftStyle(), radius: draft.radiusM }).addTo(this.zoneDraft.layer);
    this.zoneDraft.shape = circle;

    // East edge of the circle.
    const edgeOf = (c, r) => L.latLng(c.lat, c.lng + r / (111320 * Math.cos((c.lat * Math.PI) / 180)));

    const pin = this.draftHandle(center, "zone-pin", 18, "Drag to move");
    const handle = this.draftHandle(edgeOf(center, draft.radiusM), "zone-handle", 16, formatDistance(draft.radiusM));

    pin.on("drag", (event) => {
      const c = event.target.getLatLng();
      circle.setLatLng(c);
      handle.setLatLng(edgeOf(c, circle.getRadius()));
    });
    pin.on("dragend", (event) => {
      const c = event.target.getLatLng();
      this.emitDraft({ ...draft, lat: c.lat, lng: c.lng, radiusM: circle.getRadius() });
    });

    const radiusFrom = (latlng) =>
      Math.min(ZONE_RADIUS_MAX_M, Math.max(ZONE_RADIUS_MIN_M, Math.round(center.distanceTo(latlng))));
    handle.on("drag", (event) => {
      const r = radiusFrom(event.target.getLatLng());
      circle.setRadius(r);
      handle.setTooltipContent(formatDistance(r));
      handle.openTooltip();
      this.zoneDraft.onResize?.(r);
    });
    handle.on("dragend", (event) => {
      const r = radiusFrom(event.target.getLatLng());
      handle.closeTooltip(); // the redraw replaces this handle; do not leave its label behind
      this.emitDraft({ ...draft, radiusM: r });
    });
  }

  drawPolygonDraft(draft) {
    const points = draft.points;
    const style = this.draftStyle();
    const shape = points.length >= 3
      ? L.polygon(points, style)
      : L.polyline(points, { ...style, fill: false });
    shape.addTo(this.zoneDraft.layer);
    this.zoneDraft.shape = shape;
    const closed = points.length >= 3;

    points.forEach((point, index) => {
      const corner = this.draftHandle(point, "zone-vertex", 16, "Drag to move · click to remove");
      corner.on("drag", (event) => {
        const moved = points.map((p, i) => (i === index ? [event.latlng.lat, event.latlng.lng] : p));
        shape.setLatLngs(moved);
      });
      corner.on("dragend", (event) => {
        const ll = event.target.getLatLng();
        this.emitDraft({ ...draft, points: points.map((p, i) => (i === index ? [ll.lat, ll.lng] : p)) });
      });
      corner.on("click", () => {
        if (this.justDragged()) return;
        this.emitDraft({ ...draft, points: points.filter((_, i) => i !== index) });
      });
    });

    // Mid-edge pins: drag or click to add a corner there.
    if (points.length >= 2 && points.length < MAX_POLYGON_POINTS) {
      const edges = closed ? points.length : points.length - 1;
      for (let i = 0; i < edges; i++) {
        const a = points[i];
        const b = points[(i + 1) % points.length];
        const insertAt = (ll) => {
          const next = [...points];
          next.splice(i + 1, 0, [ll.lat, ll.lng]);
          this.emitDraft({ ...draft, points: next });
        };
        const mid = this.draftHandle([(a[0] + b[0]) / 2, (a[1] + b[1]) / 2], "zone-mid", 12, "Drag to add a corner");
        mid.on("drag", (event) => {
          const next = [...points];
          next.splice(i + 1, 0, [event.latlng.lat, event.latlng.lng]);
          shape.setLatLngs(next);
        });
        mid.on("dragend", (event) => insertAt(event.target.getLatLng()));
        mid.on("click", (event) => {
          if (!this.justDragged()) insertAt(event.target.getLatLng());
        });
      }
    }
  }

  // Live radius while the edge handle is dragged (for the form slider).
  onZoneDraftResize(callback) {
    if (this.zoneDraft) this.zoneDraft.onResize = callback;
  }

  endZoneDraft() {
    if (!this.zoneDraft) return;
    this.map.off("click", this.zoneDraft.onClick);
    this.zoneDraft.layer.remove();
    this.map.getContainer().classList.remove("is-placing");
    this.zoneDraft = null;
  }

  clearLive() {
    if (!this.hasLiveLocation) return;
    this.hasLiveLocation = false;
    this.liveKey = "";
    this.liveMarker.remove();
    this.accuracyCircle.remove();
  }

  setParentLocation(lat, lng) {
    if (!this.isValidLocation(lat, lng)) return false;
    const location = [Number(lat), Number(lng)];
    if (!this.parentMarker) {
      this.parentMarker = L.marker(location, {
        icon: L.divIcon({
          className: "you-marker-wrap",
          html: '<div class="you-marker"></div>',
          iconSize: [16, 16],
          iconAnchor: [8, 8]
        }),
        zIndexOffset: 1100,
        keyboard: false
      })
        .bindTooltip("You", { direction: "top", offset: [0, -10] })
        .addTo(this.map);
    } else {
      this.parentMarker.setLatLng(location);
    }
    return true;
  }

  fitChildAndParent() {
    if (!this.parentMarker) return;
    if (!this.hasLiveLocation) {
      this.map.setView(this.parentMarker.getLatLng(), APP_CONFIG.map.defaultZoom || 16);
      return;
    }
    this.map.fitBounds(
      L.latLngBounds([this.liveMarker.getLatLng(), this.parentMarker.getLatLng()]),
      { padding: [60, 60], maxZoom: APP_CONFIG.map.defaultZoom || 16 }
    );
  }

  // Trail for the last 24 h or for one day. Dots for new points are added
  // and dots that left the set are removed; they are drawn on a canvas so a
  // whole day (thousands of points) stays responsive. fit: zoom to the trail.
  setHistory(points, { fit = false } = {}) {
    const valid = (points || []).filter((p) => this.isValidLocation(p?.lat, p?.lng));
    this.trailLine.setLatLngs(valid.map((p) => [p.lat, p.lng]));

    const keep = new Set();
    const trail = cssVar("--trail");
    const fill = cssVar("--surface");

    valid.forEach((p) => {
      const key = String(p.key ?? p.timestamp ?? `${p.lat},${p.lng}`);
      keep.add(key);
      if (this.historyDots.has(key)) return;

      const time = p.timestamp
        ? new Date(p.timestamp).toLocaleString([], { weekday: "short", hour: "2-digit", minute: "2-digit", second: "2-digit" })
        : "Unknown time";
      const dot = L.circleMarker([p.lat, p.lng], {
        renderer: this.dotRenderer,
        radius: 3.5,
        weight: 2,
        color: trail,
        fillColor: fill,
        fillOpacity: 1
      }).bindTooltip(
        `<strong>${escapeHtml(time)}</strong><br>${p.lat.toFixed(5)}, ${p.lng.toFixed(5)}`,
        { direction: "top", offset: [0, -4] }
      );
      dot.addTo(this.historyLayer);
      this.historyDots.set(key, dot);
    });

    this.historyDots.forEach((dot, key) => {
      if (!keep.has(key)) {
        this.historyLayer.removeLayer(dot);
        this.historyDots.delete(key);
      }
    });

    if (fit && valid.length) {
      this.map.fitBounds(this.trailLine.getBounds(), { padding: [50, 50], maxZoom: 17 });
    }
  }

  // Ring around one history point (clicked in the list).
  highlightPoint(lat, lng) {
    if (!this.isValidLocation(lat, lng)) return;
    if (!this.highlight) {
      this.highlight = L.circleMarker([lat, lng], {
        radius: 10,
        weight: 3,
        color: cssVar("--accent"),
        fill: false,
        interactive: false
      }).addTo(this.map);
    } else {
      this.highlight.setLatLng([lat, lng]).addTo(this.map);
    }
    this.focusPoint(lat, lng);
  }

  clearHighlight() {
    this.highlight?.remove();
  }

  centerOnLive() {
    if (!this.hasLiveLocation) return false;
    this.map.setView(this.liveMarker.getLatLng(), Math.max(this.map.getZoom(), APP_CONFIG.map.defaultZoom || 16), {
      animate: true
    });
    return true;
  }
}
