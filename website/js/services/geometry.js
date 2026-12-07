/* =========================================================
   GEOMETRY — distances and safe-zone shapes
   Mirrors the firmware (geofence.c): a zone is a circle (lat, lng,
   radiusM) or a polygon (points: [[lat, lng], ...]); "excess" is the signed
   distance to the zone edge in metres, negative inside. Polygons use a
   local flat projection, accurate for zones of a few kilometres.
   ========================================================= */

const EARTH_R = 6371000;
const M_PER_DEG = 111320;
const RAD = Math.PI / 180;

export const MAX_POLYGON_POINTS = 16; // GEOFENCE_MAX_POINTS in firmware

export function distanceM(lat1, lng1, lat2, lng2) {
  const dLat = (lat2 - lat1) * RAD;
  const dLng = (lng2 - lng1) * RAD;
  const a = Math.sin(dLat / 2) ** 2 + Math.cos(lat1 * RAD) * Math.cos(lat2 * RAD) * Math.sin(dLng / 2) ** 2;
  return 2 * EARTH_R * Math.atan2(Math.sqrt(a), Math.sqrt(1 - a));
}

// Points relative to (lat0, lng0) in metres: [x east, y north].
function project(points, lat0, lng0) {
  const kx = M_PER_DEG * Math.cos(lat0 * RAD);
  return points.map(([lat, lng]) => [(lng - lng0) * kx, (lat - lat0) * M_PER_DEG]);
}

function polygonExcessM(points, lat, lng) {
  const p = project(points, lat, lng);
  let inside = false;
  let best = Infinity;
  for (let i = 0, j = p.length - 1; i < p.length; j = i++) {
    const [xi, yi] = p[i];
    const [xj, yj] = p[j];
    if ((yi > 0) !== (yj > 0) && ((xj - xi) * (0 - yi)) / (yj - yi) + xi > 0) inside = !inside;
    const dx = xj - xi;
    const dy = yj - yi;
    const len2 = dx * dx + dy * dy;
    const t = len2 > 0 ? Math.min(1, Math.max(0, -(xi * dx + yi * dy) / len2)) : 0;
    best = Math.min(best, Math.hypot(xi + t * dx, yi + t * dy));
  }
  return inside ? -best : best;
}

export function zoneExcessM(zone, lat, lng) {
  if (zone.type === "polygon") return polygonExcessM(zone.points, lat, lng);
  return distanceM(lat, lng, zone.lat, zone.lng) - zone.radiusM;
}

export function centroid(points) {
  const n = points.length || 1;
  return {
    lat: points.reduce((s, p) => s + p[0], 0) / n,
    lng: points.reduce((s, p) => s + p[1], 0) / n
  };
}

export function polygonAreaM2(points) {
  if (points.length < 3) return 0;
  const c = centroid(points);
  const p = project(points, c.lat, c.lng);
  let sum = 0;
  for (let i = 0, j = p.length - 1; i < p.length; j = i++) sum += p[j][0] * p[i][1] - p[i][0] * p[j][1];
  return Math.abs(sum) / 2;
}

function segmentsCross(a, b, c, d) {
  const cross = (p, q, r) => (q[0] - p[0]) * (r[1] - p[1]) - (q[1] - p[1]) * (r[0] - p[0]);
  const d1 = cross(c, d, a);
  const d2 = cross(c, d, b);
  const d3 = cross(a, b, c);
  const d4 = cross(a, b, d);
  return ((d1 > 0 && d2 < 0) || (d1 < 0 && d2 > 0)) && ((d3 > 0 && d4 < 0) || (d3 < 0 && d4 > 0));
}

// True when two non-adjacent edges cross (an "hourglass" shape).
export function polygonSelfIntersects(points) {
  const n = points.length;
  if (n < 4) return false;
  const c = centroid(points);
  const p = project(points, c.lat, c.lng);
  for (let i = 0; i < n; i++) {
    for (let j = i + 1; j < n; j++) {
      if (j === i + 1 || (i === 0 && j === n - 1)) continue; // adjacent edges share a corner
      if (segmentsCross(p[i], p[(i + 1) % n], p[j], p[(j + 1) % n])) return true;
    }
  }
  return false;
}

// Square around a centre, used when switching a circle to a custom shape.
export function squareAround(lat, lng, halfSideM) {
  const dLat = halfSideM / M_PER_DEG;
  const dLng = halfSideM / (M_PER_DEG * Math.cos(lat * RAD));
  return [
    [lat + dLat, lng - dLng],
    [lat + dLat, lng + dLng],
    [lat - dLat, lng + dLng],
    [lat - dLat, lng - dLng]
  ];
}

// Smallest circle centred on the centroid that contains every corner.
export function circleAround(points) {
  const c = centroid(points);
  const r = Math.max(...points.map(([lat, lng]) => distanceM(c.lat, c.lng, lat, lng)));
  return { lat: c.lat, lng: c.lng, radiusM: r };
}

export function formatDistance(m) {
  if (m == null) return "";
  return m >= 1000 ? `${(m / 1000).toFixed(1)} km` : `${Math.round(m)} m`;
}

export function formatArea(m2) {
  return m2 >= 100000 ? `${(m2 / 1e6).toFixed(2)} km²` : `${Math.round(m2).toLocaleString()} m²`;
}
