/* =========================================================
   GEOCODE SERVICE — place names for coordinates
   Reverse geocoding with OpenStreetMap Nominatim (no API key). The public
   service allows at most one request per second and asks clients to cache,
   so requests are queued 1.1 s apart, results are cached in memory and in
   localStorage, and a point within ~40 m of an already named point reuses
   that name. Data © OpenStreetMap contributors (attribution is on the map).
   ========================================================= */

import { distanceM } from "./geometry.js";

const ENDPOINT = "https://nominatim.openstreetmap.org/reverse";
const MIN_SPACING_MS = 1100;
const REUSE_DISTANCE_M = 40;
const STORAGE_KEY = "guardian_beacon_places";
const STORAGE_LIMIT = 150;

const cache = new Map();          // "lat,lng" (4 decimals) -> name | null
const pending = new Map();        // same key -> Promise
let queue = Promise.resolve();
let lastRequestAt = 0;

function cacheKey(lat, lng) {
  return `${lat.toFixed(4)},${lng.toFixed(4)}`;
}

function loadStored() {
  try {
    const stored = JSON.parse(localStorage.getItem(STORAGE_KEY) || "[]");
    if (Array.isArray(stored)) stored.forEach(([key, name]) => cache.set(key, name));
  } catch {
    // Storage unavailable or corrupted: start with an empty cache.
  }
}

function saveStored() {
  try {
    const entries = [...cache.entries()].filter(([, name]) => name).slice(-STORAGE_LIMIT);
    localStorage.setItem(STORAGE_KEY, JSON.stringify(entries));
  } catch {
    // Private mode / quota: the in-memory cache still works.
  }
}

// Short, readable label: "Connaught Place, New Delhi" rather than the full
// postal address.
function formatPlace(result) {
  const a = result?.address || {};
  const pick = (...keys) => keys.map((k) => a[k]).find(Boolean);
  const parts = [
    pick("amenity", "building", "shop", "tourism", "leisure", "school", "road", "pedestrian", "footway"),
    pick("neighbourhood", "suburb", "quarter", "city_district", "hamlet"),
    pick("city", "town", "village", "municipality", "county", "state_district")
  ].filter(Boolean);
  const unique = parts.filter((p, i) => parts.indexOf(p) === i);
  if (unique.length) return unique.join(", ");
  const display = typeof result?.display_name === "string" ? result.display_name : "";
  return display.split(",").map((s) => s.trim()).filter(Boolean).slice(0, 3).join(", ") || null;
}

function nearbyName(lat, lng) {
  for (const [key, name] of cache) {
    if (!name) continue;
    const [kLat, kLng] = key.split(",").map(Number);
    if (distanceM(lat, lng, kLat, kLng) <= REUSE_DISTANCE_M) return name;
  }
  return undefined;
}

async function request(lat, lng) {
  const wait = Math.max(0, lastRequestAt + MIN_SPACING_MS - Date.now());
  if (wait) await new Promise((resolve) => setTimeout(resolve, wait));
  lastRequestAt = Date.now();

  const lang = (navigator.language || "en").split(",")[0];
  const url = `${ENDPOINT}?format=jsonv2&zoom=18&addressdetails=1&lat=${lat}&lon=${lng}&accept-language=${encodeURIComponent(lang)}`;
  const response = await fetch(url, { headers: { Accept: "application/json" } });
  if (!response.ok) throw new Error(`Nominatim responded ${response.status}`);
  return formatPlace(await response.json());
}

loadStored();

export const geocodeService = {
  // Resolves to a place name, or null when none is available. Never rejects.
  placeName(lat, lng) {
    lat = Number(lat);
    lng = Number(lng);
    if (!Number.isFinite(lat) || !Number.isFinite(lng)) return Promise.resolve(null);

    const key = cacheKey(lat, lng);
    if (cache.has(key)) return Promise.resolve(cache.get(key));
    const near = nearbyName(lat, lng);
    if (near !== undefined) return Promise.resolve(near);
    if (pending.has(key)) return pending.get(key);

    const job = queue.then(() => request(lat, lng)).then(
      (name) => {
        cache.set(key, name);
        if (name) saveStored();
        return name;
      },
      (error) => {
        console.warn("Place lookup failed:", error.message || error);
        return null; // not cached: a later update retries
      }
    ).finally(() => pending.delete(key));

    queue = job.catch(() => {});
    pending.set(key, job);
    return job;
  },

  distanceM
};
