/* A stand-in coordinator for looking at the UI without rebooting the board:
 * the JSON shapes of http_server.c, a little state, no radio. */
import http from "node:http";
import { parseHhmm, sampleAt, usedDay } from "../src/lib/adaptive.ts";

/* The first four are referred to by index below: add devices after them. */
const devices = [
  { ieee: "0x001788010bd6f2a1", short_addr: 0x046b, name: "Sofa strip", manufacturer: "Signify Netherlands B.V.", model: "LST002", online: true, last_seen_s_ago: 4, lqa: 114,
    endpoints: [{ ep: 11, device_id: 0x0210, features: ["onoff", "brightness", "color_temp", "color"], on: true, brightness_pct: 61, kelvin: 2700, min_kelvin: 2000, max_kelvin: 6500, hue: 30, sat: 60, color_mode: "color_temp", curves: { level: true, chroma: true }, input_pct: 40 }] },
  { ieee: "0x7cb03eaa0a0c5e12", short_addr: 0xa2b4, name: "Desk spot", manufacturer: "OSRAM", model: "PAR16 50 TW", online: true, last_seen_s_ago: 9, lqa: 98,
    endpoints: [{ ep: 3, device_id: 0x0220, features: ["onoff", "brightness", "color_temp"], on: false, brightness_pct: 30, kelvin: 3000, min_kelvin: 2700, max_kelvin: 6500, hue: null, sat: null, color_mode: "color_temp", curves: { level: false, chroma: false }, input_pct: null }] },
  { ieee: "0x00158d0002a1b2c3", short_addr: 0x4b86, name: "Hall relay", manufacturer: "Sonoff", model: "ZBMINI", online: false, last_seen_s_ago: 900, lqa: 60,
    endpoints: [{ ep: 1, device_id: 0x0100, features: ["onoff"], on: null, brightness_pct: null, kelvin: null, min_kelvin: null, max_kelvin: null, hue: null, sat: null, color_mode: null, curves: { level: false, chroma: false }, input_pct: null }] },
  { ieee: "0x00178801095e4149", short_addr: 0x4149, name: "Hue button", manufacturer: "Signify Netherlands B.V.", model: "ROM001", online: true, last_seen_s_ago: 120, lqa: null,
    endpoints: [{ ep: 1, device_id: 0x0830, features: ["switch"], on: null, brightness_pct: null, kelvin: null, min_kelvin: null, max_kelvin: null, hue: null, sat: null, color_mode: null, curves: { level: false, chroma: false }, input_pct: null }] },
  /* A Matter lamp behind a hub: a made-up address, and where it really is. */
  { ieee: "0x025a42434d000001", short_addr: 0, name: "Kitchen ceiling", manufacturer: "Signify Netherlands B.V.", model: "Hue color lamp", online: true, last_seen_s_ago: 20, lqa: null,
    source: "matter", id: 1, node_id: "80106DE83124FF1E", remote_ep: 12, vendor_id: 0x100b, product_id: 3, bridged: true, thread: false, verified: false, needs_pairing: false, ota: null,
    endpoints: [{ ep: 1, device_id: 0, features: ["onoff", "brightness", "color_temp", "color"], on: true, brightness_pct: 80, kelvin: 3000, min_kelvin: 2000, max_kelvin: 6500, hue: 30, sat: 50, color_mode: "color_temp", curves: { level: false, chroma: false }, input_pct: null }] },
  /* A local Matter-over-Thread lamp (KAJPLATS): supports Thread OTA. */
  { ieee: "0x025a42434d000002", short_addr: 0, name: "Desk bulb", manufacturer: "IKEA of Sweden", model: "KAJPLATS E27 WS", online: true, last_seen_s_ago: 12, lqa: null,
    source: "matter", id: 2, node_id: "0000000000000007", remote_ep: 1, vendor_id: 0x117c, product_id: 0x4111, bridged: false, thread: true, verified: false, needs_pairing: false,
    ota: { protocol: "matter", software_version: 16777220, software_version_string: "1.0.4", hw_version: 1, has_requestor: true, update_possible: true, read_s_ago: 60, queried_s_ago: null },
    endpoints: [{ ep: 1, device_id: 0, features: ["onoff", "brightness", "color_temp"], on: true, brightness_pct: 70, kelvin: 2700, min_kelvin: 2200, max_kelvin: 4000, hue: null, sat: null, color_mode: "color_temp", curves: { level: false, chroma: false }, input_pct: null }] },
  /* A Matter wheel with three channels, each turned up, turned down and pressed. */
  { ieee: "0x025a424352000001", short_addr: null, name: "BILRESA scroll wheel", manufacturer: "IKEA of Sweden", model: "BILRESA scroll wheel", online: true, last_seen_s_ago: 30, lqa: null, rssi: null, child: null, parent: null,
    source: "matter", id: 1, node_id: "0000000000000009", vendor_id: 0x117c, product_id: 0x8000, icd: true, thread: true, needs_pairing: false, ota: null, all_channels: false,
    endpoints: [1, 2, 3, 4, 5, 6, 7, 8, 9].map((ep) => ({ ep, device_id: 15, features: ep % 3 ? ["switch", "scroll"] : ["switch"], switch_multi_press_max: ep % 3 ? 18 : 3, switch_feature_map: ep % 3 ? 22 : 30 })) },
];
/* A pairing walks through the firmware's steps, a second or so each. */
const PAIR_STEPS = ["find", "pase", "arm", "csr", "root", "noc", "case", "complete", "read"];
let pairing = { state: "idle", step: "idle", error: "", node_id: "", lamps: 0, s_ago: 0, started: 0 };
/* The device endpoints shown in Matter on their own: a lamp or sensor is one, a
 * remote one for itself and one per button set up on it - as the bridge counts them. */
function matterDevices() {
  const list = [];
  for (const d of devices) for (const e of d.endpoints) {
    if (!e.matter) continue;
    if (e.features.includes("motion")) list.push({ ieee: d.ieee, ep: e.ep, kind: "occupancy", endpoint: 0, reachable: 1, writes: 0, last_err: "" });
    else if (e.features.includes("switch") || !e.features.includes("onoff")) {
      const keys = buttons.filter((x) => x.source === "zigbee" && x.ieee === d.ieee && x.ep === e.ep);
      if (!keys.length) continue;
      const remote = { ieee: d.ieee, ep: e.ep, kind: "remote", endpoint: 0, reachable: 1, writes: 0, last_err: "" };
      list.push(remote);
      for (const b of keys) list.push({ ieee: d.ieee, ep: e.ep, kind: "switch", key: b.key, button: b.id, remote, endpoint: 0, reachable: 1, writes: 0, last_err: "" });
    } else list.push({ ieee: d.ieee, ep: e.ep, kind: "light", endpoint: 0, reachable: d.online ? 1 : 0, writes: 0, last_err: "" });
  }
  list.forEach((x, i) => { x.endpoint = 20 + i; });
  for (const x of list) if (x.remote) x.remote = x.remote.endpoint;
  return { devices: list.length, devices_skipped: 0, devices_low_memory: false, device_list: list };
}

function pairingNow() {
  if (pairing.state !== "running") return pairing;
  const i = Math.floor((Date.now() - pairing.started) / 700);
  if (i < PAIR_STEPS.length) return { ...pairing, step: PAIR_STEPS[i] };
  pairing = { ...pairing, state: "done", step: "done", node_id: "C09E35354A5B1A02", lamps: 1 };
  return pairing;
}
/* A light on a pin: listed as a device under a made-up address, wired through /api/lights. */
const wiredEp = () => ({ ep: 1, device_id: 0, features: ["onoff"], on: false, brightness_pct: null, kelvin: null, min_kelvin: null, max_kelvin: null, hue: null, sat: null, color_mode: null, curves: { level: false, chroma: false }, input_pct: null });
const wired = (id, name, gpio) => refreshWired({ ieee: `0x025a42434c00${id.toString(16).padStart(4, "0")}`, short_addr: 0, name, manufacturer: "", model: "", online: false, last_seen_s_ago: 0, lqa: null,
  source: "gpio", id, kind: "onoff", gpio, gpio_warm: null, active_low: false, power_on: "off", pwm_hz: 4882, pwm_phase: null, cold_kelvin: 6500, warm_kelvin: 2700, gpio_neutral: null, neutral_kelvin: 4000, mix: "constant", mix_curves: { cold: null, neutral: null, warm: null }, pixels: 30, order: "grb", rgbw: false, reversed: false,
  layout: "line", first_led: 0, rainbow_pct: 100, white_kelvin: 4000, calibration: { red: 100, green: 100, blue: 100 }, endpoints: [wiredEp()] });
/* gradient.h's sets: what a strip of ours runs, and what a Hue lamp is offered. */
const STRIP_EFFECTS = ["rainbow", "aurora", "candle", "fireplace", "sparkle"];
const HUE_EFFECTS = ["rainbow", "candle", "fireplace", "sparkle", "opal", "glisten", "underwater", "cosmos", "sunbeam", "enchant"];
/* What http_server.c derives from the wiring: the model line and, for tunable white, the abilities. */
function refreshWired(d) {
  const e = d.endpoints[0], three = d.kind === "cwnwww", strip = d.kind === "strip", cwww = d.kind === "cwww" || three, dims = cwww || d.kind === "dim" || strip;
  d.online = d.gpio != null && (!cwww || d.gpio_warm != null) && (!three || d.gpio_neutral != null);
  d.model = !d.online ? "" : strip ? `GPIO ${d.gpio}, ${d.pixels ?? 30} LEDs` : three ? `GPIO ${d.gpio} + ${d.gpio_neutral} + ${d.gpio_warm}` : cwww ? `GPIO ${d.gpio} + ${d.gpio_warm}` : `GPIO ${d.gpio}`;
  e.features = strip ? ["onoff", "brightness", "color_temp", "color", "gradient", "effects"] : cwww ? ["onoff", "brightness", "color_temp"] : dims ? ["onoff", "brightness"] : ["onoff"];
  e.min_kelvin = strip || cwww ? d.warm_kelvin : null; e.max_kelvin = strip || cwww ? d.cold_kelvin : null;
  e.color_mode = strip ? e.color_mode ?? "color_temp" : cwww ? "color_temp" : null;
  e.brightness_pct = dims ? e.brightness_pct ?? 60 : null;
  e.kelvin = cwww || strip ? e.kelvin ?? 4000 : null;
  if (strip) e.gradient ??= null; else delete e.gradient;
  if (strip) { e.effects = d.online ? STRIP_EFFECTS : []; e.effect ??= null; } else { delete e.effects; delete e.effect; }
  return d;
}
/* What each device's OTA client said. The PAR16 and the Hue button run versions
 * the real Zigbee2MQTT index has newer images for; the strip has not said yet. */
devices[0].ota = { ep: 11, manufacturer_code: null, image_type: null, file_version: null, hw_version: null, queried_s_ago: null };
devices[1].ota = { ep: 3, manufacturer_code: 0x110c, image_type: 3, file_version: 0x01020509, hw_version: null, queried_s_ago: 3600 };
devices[2].ota = { ep: null, manufacturer_code: null, image_type: null, file_version: null, hw_version: null, queried_s_ago: null };
devices[3].ota = { ep: 1, manufacturer_code: 0x1015, image_type: 913, file_version: 0x00020003, hw_version: 1, queried_s_ago: 86000 };
/* A remote that has said nothing since boot: asking it answers only after the
 * "press" the page asks for, faked as eight seconds. The identity is made up. */
devices.push({ ieee: "0xec1bbdfffe397735", short_addr: 0x7c21, name: "Sound controller", manufacturer: "IKEA of Sweden", model: "SYMFONISK Sound Controller", online: true, last_seen_s_ago: 3000, lqa: null,
  endpoints: [{ ep: 1, device_id: 0x0820, features: ["switch"], on: null, brightness_pct: null, kelvin: null, min_kelvin: null, max_kelvin: null, hue: null, sat: null, color_mode: null, curves: { level: false, chroma: false }, input_pct: null }],
  ota: { ep: null, manufacturer_code: null, image_type: null, file_version: null, hw_version: null, queried_s_ago: null } });
/* A Hue dimmer as an older build recorded it: its battery endpoint 2 taken for
 * a second remote. The page must still show one remote. */
const remoteEp = (ep, device_id) => ({ ep, device_id, features: ["switch"], on: null, brightness_pct: null, kelvin: null, min_kelvin: null, max_kelvin: null, hue: null, sat: null, color_mode: null, curves: { level: false, chroma: false }, input_pct: null });
devices.push({ ieee: "0x00178801086a4064", short_addr: 0x938b, name: "Hallway dimmer", manufacturer: "Philips", model: "RWL021", online: true, last_seen_s_ago: 600, lqa: null,
  endpoints: [remoteEp(1, 0x0830), remoteEp(2, 0x000c)],
  ota: { ep: null, manufacturer_code: null, image_type: null, file_version: null, hw_version: null, queried_s_ago: null } });
/* Two motion sensors: a Xiaomi set up on the living room, a Hue not yet. */
const sensorEp = (ep, reports_clear) => ({ ...remoteEp(ep, 0x0107), features: ["motion"], reports_clear });
devices.push({ ieee: "0x00158d00014dc9e0", short_addr: 0x1386, name: "Hall motion", manufacturer: "", model: "lumi.sensor_motion", online: true, last_seen_s_ago: 40, lqa: null,
  endpoints: [sensorEp(1, false)], ota: null });
devices.push({ ieee: "0x0017880106a1b2c3", short_addr: 0x4411, name: "Hue motion sensor", manufacturer: "Signify Netherlands B.V.", model: "SML001", online: true, last_seen_s_ago: 300, lqa: null,
  endpoints: [sensorEp(2, true)], ota: null });
const sleepy = (d) => d.endpoints.every((e) => e.features.includes("switch") || e.features.includes("motion"));
devices.push(wired(1, "Porch lamp", 4));
devices.push(Object.assign(wired(2, "Desk strip", 18), { kind: "cwww", gpio_warm: 19, pwm_hz: 9765, pwm_phase: 0 }));
refreshWired(devices[devices.length - 1]);
devices.push(Object.assign(wired(3, "Shelf strip", 20), { kind: "dim", pwm_hz: 4882, pwm_phase: 0 }));
refreshWired(devices[devices.length - 1]);
devices.push(Object.assign(wired(4, "Ceiling panel", 21), { kind: "cwnwww", gpio_neutral: 22, gpio_warm: 23, pwm_hz: 4882, pwm_phase: 0 }));
refreshWired(devices[devices.length - 1]);
/* A Light Node: three lamps would be the same, and a control endpoint is what makes it one. */
devices.push({ ieee: "0x404ccafffe42c504", short_addr: 0xc5a2, name: "Porch node", manufacturer: "Elixcon", model: "LightNode", source: "zigbee", online: true, last_seen_s_ago: 4, lqa: 140, rssi: -52, parent: null, child: false,
  endpoints: [
    { ep: 1, device_id: 0x0102, features: ["onoff", "brightness", "color_temp"], on: false, brightness_pct: 40, kelvin: 3000, min_kelvin: 2700, max_kelvin: 6500, hue: null, sat: null, color_mode: "color_temp", curves: { level: false, chroma: false }, input_pct: null },
    { ep: 200, device_id: 0x0005, features: ["switch", "node"], on: null, brightness_pct: null, kelvin: null, min_kelvin: null, max_kelvin: null, hue: null, sat: null, color_mode: null, curves: { level: false, chroma: false }, input_pct: null, node_wifi: "off", node_ip: null },
  ] });
devices.push(Object.assign(wired(5, "Counter LEDs", 5), { kind: "strip", pixels: 60 }));
refreshWired(devices[devices.length - 1]);
/* An SK6812 RGBW ring: 2700 K white LED, 1800-4000 K, closed loop. */
devices.push(Object.assign(wired(6, "Ceiling ring", 6), { kind: "strip", pixels: 24, rgbw: true, layout: "loop", first_led: 6,
  white_kelvin: 2700, warm_kelvin: 1800, cold_kelvin: 4000, calibration: { red: 100, green: 92, blue: 105 } }));
refreshWired(devices[devices.length - 1]);
/* A Hue gradient strip, and an ordinary Hue bulb that lists the same cluster. */
const hueEp = (extra) => ({ ep: 11, device_id: 0x010d, features: ["onoff", "brightness", "color_temp", "color", "gradient", "effects"], on: true, brightness_pct: 70, kelvin: 2700, min_kelvin: 2000, max_kelvin: 6500, hue: 30, sat: 60, color_mode: "color_temp", curves: { level: false, chroma: false }, input_pct: null, effects: HUE_EFFECTS, effect: null, ...extra });
devices.push({ ieee: "0x001788010c5d6e7f", short_addr: 0x5a11, name: "TV gradient strip", manufacturer: "Signify Netherlands B.V.", model: "LCX004", online: true, last_seen_s_ago: 4, lqa: 190,
  endpoints: [hueEp({ gradient: { colors: [{ hue: 20, sat: 90 }, { hue: 300, sat: 70 }, { hue: 220, sat: 85 }], state: "shown" } })], ota: null });
devices.push({ ieee: "0x001788010c5d6e80", short_addr: 0x5a12, name: "Reading lamp", manufacturer: "Signify Netherlands B.V.", model: "LCA001", online: true, last_seen_s_ago: 9, lqa: 170,
  endpoints: [hueEp({ gradient: null, no_gradient: true })], ota: null });
/* How a room offers Adaptive Lighting, and whether it runs; pct and offset_k are filled in by syncGroup. */
const alOff = () => ({ expose: "off", active: false, reason: "off", pct: null, offset_k: null });
const groups = [
  { id: 1, name: "Living room", members: [{ ieee: devices[0].ieee, ep: 11, name: "Sofa strip", online: true, brightness: true, on: true, brightness_pct: 61 }, { ieee: devices[1].ieee, ep: 3, name: "Desk spot", online: true, brightness: true, on: false, brightness_pct: 30 }], on: true, brightness_pct: 40,
    turn_on: "last", adaptive: { ...alOff(), expose: "mode_select" } },
  { id: 2, name: "Hall", members: [{ ieee: devices[2].ieee, ep: 1, name: "Hall relay", online: false, brightness: false, on: null, brightness_pct: null }], on: null, brightness_pct: null, turn_on: "last", adaptive: alOff() },
];
const buttons = [
  { id: 1, name: "BOOT button", source: "gpio", ieee: null, ep: null, key: null, gpio: 9, inverted: true, pull: "up", pressed: false, level: 1, last_event_ms: null,
    events: { short: [{ group: 1, when: "always", arg: 30, do: "toggle", value: 60 }], long: [{ group: 1, when: "always", arg: 30, do: "dim_cycle", value: 6 }], double: [{ group: 1, when: "below", arg: 30, do: "set", value: 80 }, { group: 1, when: "always", arg: 30, do: "set", value: 30 }] } },
  { id: 2, name: "Hue button", source: "zigbee", ieee: devices[3].ieee, ep: 1, key: 0, gpio: null, inverted: false, pull: "none", pressed: null, level: null, last_event_ms: 45000,
    events: { short: [{ group: 1, when: "always", arg: 30, do: "toggle", value: 60 }], long: [], double: [] } },
  { id: 3, name: "Hall motion", source: "sensor", ieee: "0x00158d00014dc9e0", ep: 1, key: null, gpio: null, inverted: false, pull: "none", pressed: null, level: null, last_event_ms: 40000,
    clear_s: 120, occupied: true, clear_in_ms: 80000, delayed: null,
    events: { motion: [{ group: 1, when: "sun_down", arg: 0, do: "on", value: 60, delay: 0 }],
      clear: [{ group: 1, when: "always", arg: 0, do: "set", value: 20, delay: 0 }, { group: 1, and: true, when: "always", arg: 0, do: "off", value: 60, delay: 60 }] } },
];
const curves = {
  [`${devices[0].ieee}/11`]: { level: { points: [[1, 1], [25, 6], [50, 20], [75, 50], [100, 100]] }, chroma: { stops: [{ at: 1, hue: 12, sat: 90 }, { at: 35, kelvin: 2200 }, { at: 100, kelvin: 5000 }] } },
};
let permit = 0, seq = 10, boot = Date.now();
const remotes = [{ seq: 9, ieee: devices[3].ieee, ep: 1, key: 0, event: "click", ago_ms: 45000, name: "Hue button" }];
const auth = { mode: "open", authorized: true, keys: 0, failsafe_left_s: 0, needs_key: false, current: null };
/* The one Zigbee device firmware stream. MOCK_LAYOUT=old shows a box that still
 * has the unused partition for it. A notified device "downloads" it over a minute. */
const zota = { layout: process.env.MOCK_LAYOUT === "old" ? "old" : "current", source: null, fetching: false, image: null, target: null, transfer: null, queries: 3, refused: 3, error: null,
  last_query: { ieee: devices[1].ieee, short_addr: 0xa2b4, manufacturer_code: 0x110c, image_type: 3, file_version: 0x01020509, s_ago: 3600, answer: "no image selected" } };
const RING = 16384;
function zotaStatus() {
  const t = zota.transfer, now = Date.now();
  if (t && t.status === null) {
    t.offset = Math.min(t.size, Math.round(((now - t.started) / 60000) * t.size));
    if (t.offset >= t.size) { t.status = 0; zota.target = null; const d = devices.find((x) => x.ieee === t.ieee); if (d?.ota) d.ota.file_version = t.to_version; }
  }
  const state = zota.fetching ? "fetching" : t && t.status === null ? "serving" : !zota.image ? "idle" : t ? (t.status === 0 ? "finished" : "failed") : "ready";
  return { state, ring: state === "serving" || state === "fetching" ? RING : 0, buffered: state === "serving" ? Math.min(RING - 1024, t.size - t.offset) : 0, source: zota.source,
    image: zota.image, error: zota.error, target: zota.target, need_offset: null, need_len: null, fetches: zota.image ? 1 : 0, fetch_errors: 0, wait_responses: 0,
    transfer: t && { ieee: t.ieee, short_addr: t.short_addr, from_version: t.from_version, to_version: t.to_version, device_version: devices.find((x) => x.ieee === t.ieee)?.ota?.file_version ?? null, offset: t.offset, size: t.size,
      started_s_ago: Math.round((now - t.started) / 1000), progress_s_ago: 0, status: t.status },
    queries: zota.queries, refused: zota.refused, last_query: zota.last_query };
}
const rawBody = (req) => new Promise((r) => { const parts = []; req.on("data", (c) => parts.push(c)); req.on("end", () => r(Buffer.concat(parts))); });

/* GET /mock/ap puts the page in setup-hotspot mode, where a network is checked
 * before it is saved: password "wrong" is refused, a name not in the scan is not
 * found, anything else joins after 3 s. */
let wifiMode = "sta", pressedHotspot = false;
let wifiCheck = null;
const wifiCheckState = () => {
  if (!wifiCheck) return { state: "idle", ssid: "", reason: 0, ip: null };
  const c = wifiCheck, done = Date.now() - c.at > 3000;
  const state = !done ? "checking" : c.password === "wrong" ? "wrong_password"
    : c.ssid === "elixcon" && !c.password ? "security"
    : !["elixcon", "Guest"].includes(c.ssid) ? "not_found" : "joined";
  const reason = { wrong_password: 15, not_found: 201, security: 210 }[state] ?? 0;
  return { state, ssid: c.ssid, reason, ip: state === "joined" ? "192.168.1.77" : null };
};
/* The Zigbee channel and moving it (zb_move_channel): announced for 9 s, then
 * the routers and the coordinator change together. The survey runs 12 s; its
 * readings are the dev board's of 2026-10-05, with a busier 25 for the Wi-Fi
 * on 13. */
let zbChannel = 20;
let zbMove = null;
const moveNow = () => {
  if (!zbMove) return { state: "idle" };
  const t = (Date.now() - zbMove.at) / 1000;
  if (t >= 9 && zbChannel !== zbMove.to) zbChannel = zbMove.to;
  const state = t < 9 ? "announced" : "moved";
  return { state, from: zbMove.from, to: zbMove.to, boot: false, s_ago: Math.round(state === "moved" ? t - 9 : t) };
};
let zbSurvey = null;
const SURVEY_DBM = { 11: [-92, -92, -92, -91], 12: [-91, -92, -91, -91], 13: [-91, -90, -91, -91], 14: [-90, -90, -90, -90],
  15: [-88, -89, -90, -90], 16: [-89, -89, -89, -89], 17: [-89, -89, -89, -88], 18: [-88, -90, -89, -88],
  19: [-88, -89, -89, -89], 20: [-85, -89, -89, -89], 21: [-88, -89, -89, -90], 22: [-88, -88, -96, -89],
  23: [-88, -87, -88, -88], 24: [-86, -88, -84, -85], 25: [-75, -80, -72, -62], 26: [-86, -87, -88, -86] };
const surveyNow = () => {
  if (!zbSurvey) return { state: "idle", error: null, passes: 0, s_ago: null, channels: [], networks: [] };
  const t = (Date.now() - zbSurvey) / 1000, done = t >= 12, passes = Math.min(4, Math.floor(t / 2.7));
  return { state: done ? "done" : "running", error: null, passes: done ? 4 : passes, s_ago: Math.round(done ? t - 12 : t),
    channels: Object.entries(SURVEY_DBM).map(([c, d]) => ({ channel: Number(c), dbm: d.slice(0, done ? 4 : passes) })),
    networks: done ? [{ channel: 11, pan_id: 6754, ext_pan_id: "0xdddddddddddddddd", permit_join: false },
      { channel: 15, pan_id: 2072, ext_pan_id: "0x2380c446750c8a81", permit_join: false },
      { channel: 20, pan_id: 21086, ext_pan_id: "0x98a316fffe717cfc", permit_join: false }] : [] };
};
const status = () => ({ name: "Living Room Hub", wifi: { mode: wifiMode, connected: true, ssid: "elixcon", ip: "192.168.1.42", hostname: "living-room-hub", rssi: -61, channel: 6, weak_uplink: false, temporary_hotspot: pressedHotspot, home_ssid: "elixcon", returns_in_s: 540 },
  zigbee: { network_up: true, pan_id: 0x5fb3, channel: (moveNow(), zbChannel), channel_move: moveNow(), permit_join_remaining_s: Math.max(0, Math.round((permit - Date.now()) / 1000)), ieee: "0x404ccafffe5a1b2c", radio: { cmd_undelivered: 0, read_undelivered: 1, cmd_retried_later: 0, went_quiet: 0, corrections: 0, gate_timeouts: 0 }, ota: zotaStatus() },
  thread: { running: true, network_name: "light-hub", channel: zbChannel, pan_id: "0x5FB4", role: "leader", child_count: 1, srp_hosts: 1,
    ota: { state: "idle", ring: 0, buffered: 0, source: null, image: null, error: null, target: null, need_offset: null, need_len: null, fetches: 0, fetch_errors: 0, wait_stalls: 0, transfer: null, check: null, queries: 0, refused: 0, last_query: null } },
  device_count: devices.length, uptime_s: Math.round((Date.now() - boot) / 1000) + 5000, version: "mock-1", build: "deadbeef", ota: { partition: "app", pending_verify: false, updater: "mock-updater-1", updater_valid: true, updater_problem: null, layout: zota.layout, ...(zota.layout === "old" ? { layout_reclaim_kb: 320 } : {}) }, heap: { free: 120000, min_free: 84000, largest: 82000 },
  thermal: thermalCfg.gpio === null ? { state: "off", temp_c: null, max_c: null, trip_c: thermalCfg.trip_c, release_c: thermalCfg.trip_c - 5, trips: 0, mv: -1, held: false }
    : { state: 41.3 >= thermalCfg.trip_c ? "hot" : "ok", temp_c: 41.3, max_c: 52, trip_c: thermalCfg.trip_c, release_c: thermalCfg.trip_c - 5, trips: 0, mv: 1120, held: 41.3 >= thermalCfg.trip_c } });
let thermalCfg = { gpio: null, b: 3350, r0_ohm: 10000, rs_ohm: 10000, ntc_to: "gnd", trip_c: 75, adc_pins: [0, 1, 2, 3, 4, 5, 6] };

/* Adaptive Lighting: a fixed sun (Munich in October, in the mock's own time
 * zone), the profile, its limits and the zone, and "now" from the page's own
 * mirror of the firmware - a stand-in, so the dot always sits on the line.
 * The one profile stands in for every room's day (/api/groups/{id}/day). */
let location = { lat: 48.137, lon: 11.575 };
let adaptive = { k_midnight: -1500, k_noon: 500, k_base: 4000, pct_midnight: 20, pct_noon: 100,
  sunrise: { earliest: null, latest: null }, sunset: { earliest: null, latest: null }, pct_points: [], k_points: [] };
let timeZone = null;
function sunToday() {
  const d = new Date(), at = (h, m) => new Date(d.getFullYear(), d.getMonth(), d.getDate(), h, m).getTime() / 1000;
  return { rise: at(7, 25), noon: at(13, 3), set: at(18, 40), polar: 0 };
}
function adaptiveNow() {
  const now = Math.floor(Date.now() / 1000), sun = sunToday();
  const prof = { ...adaptive, sunrise: [parseHhmm(adaptive.sunrise.earliest), parseHhmm(adaptive.sunrise.latest)],
    sunset: [parseHhmm(adaptive.sunset.earliest), parseHhmm(adaptive.sunset.latest)] };
  const off = timeZone ? -new Date().getTimezoneOffset() * 60 : null;
  const used = usedDay(sun, now, prof, off), s = sampleAt(sun, now, prof, off);
  return { time_utc: now, sun: { ...sun, al_rise: used.rise, al_set: used.set },
    time_zone: timeZone && { ...timeZone, offset_s: -new Date().getTimezoneOffset() * 60 },
    adaptive_now: { pct: s.pct, offset_k: s.offsetK } };
}
const dayOut = () => ({ ...adaptive, offset_limit_k: 3000, base_min_k: 1500, base_max_k: 8000, max_points: 4 });
/* A change to the profile: an error, or null once it is applied. */
function mergeDay(b, zone) {
  const win = (w, was) => w === undefined ? was : w === null ? { earliest: null, latest: null } : { ...was, ...w };
  const next = { ...adaptive, ...b, sunrise: win(b.sunrise, adaptive.sunrise), sunset: win(b.sunset, adaptive.sunset) };
  const limits = [next.sunrise.earliest, next.sunrise.latest, next.sunset.earliest, next.sunset.latest].some((v) => v !== null);
  if (limits && !zone) return "sunrise and sunset limits are local clock times: send time_zone to /api/settings first";
  adaptive = next;
  return null;
}
let antenna = "none";
const settings = () => { const a = adaptiveNow(); return { backup: true, transition_ms: 800, transition_max_ms: 10000, name: "Living Room Hub",
  hostname: "living-room-hub", name_max_len: 31, antenna, thermal: thermalCfg, zigbee_channel: zbChannel, location, time_utc: a.time_utc,
  sun: a.sun, time_zone: a.time_zone }; };

const json = (res, code, body) => { res.writeHead(code, { "Content-Type": "application/json", "Cache-Control": "no-store" }); res.end(JSON.stringify(body)); };
const body = (req) => new Promise((r) => { let s = ""; req.on("data", (c) => (s += c)); req.on("end", () => { try { r(JSON.parse(s || "{}")); } catch { r({}); } }); });
const findEp = (ieee, ep) => { const d = devices.find((x) => x.ieee === ieee); return d && d.endpoints.find((e) => e.ep === Number(ep)); };
const syncGroup = (g, s) => { for (const m of g.members) { const e = findEp(m.ieee, m.ep); if (e) { m.on = e.on; m.brightness_pct = e.brightness_pct; } } g.on = g.members.some((m) => m.on) ? true : g.members.every((m) => m.on === null) ? null : false;
  g.adaptive.pct = Math.round(s.pct); g.adaptive.offset_k = Math.round(s.offset_k); };
/* Switched off or dimmed by hand: Adaptive Lighting stops. */
const endAdaptive = (g) => { if (g.adaptive.active) g.adaptive = { ...g.adaptive, active: false, reason: "off" }; };

http.createServer(async (req, res) => {
  const u = new URL(req.url, "http://x"); const p = u.pathname.split("/").filter(Boolean); const m = req.method;
  await new Promise((r) => setTimeout(r, 40));
  if (u.pathname === "/api/state") { const s = adaptiveNow().adaptive_now; groups.forEach((g) => syncGroup(g, s)); const st = status(); return json(res, 200, { status: { ...st, thread: { running: st.thread.running, ota: st.thread.ota } }, devices, groups, buttons, remotes, auth }); }
  if (u.pathname === "/api/status") return json(res, 200, status());
  if (u.pathname === "/api/auth") return json(res, 200, auth);
  if (auth.needs_key && u.pathname === "/api/auth/session" && !(await body(req)).key) return json(res, 403, { error: "this needs a key: sign in under Settings first" });
  if (auth.needs_key && u.pathname === "/api/auth/session") { Object.assign(auth, { needs_key: false, current: { id: 1, name: "Chrome" } }); return json(res, 200, { id: 1, name: "Chrome on macOS", issued: false }); }
  if (auth.needs_key && u.pathname.startsWith("/api/auth/")) return json(res, 403, { error: "this needs a key: sign in under Settings first" });
  if (u.pathname === "/api/auth/keys" && m === "GET") return json(res, 200, { keys: [{ id: 1, kind: "browser", name: "Chrome on macOS", last_used_s_ago: 3, current: true }, { id: 2, kind: "api", name: "Home Assistant", last_used_s_ago: -1, current: false }], max: 8 });
  if (u.pathname === "/api/auth/keys" && m === "POST") return json(res, 201, { id: 3, name: (await body(req)).name, issued: true, key: "K7M2Q-9XH4T-R3WZP-6NBVA" });
  if (u.pathname === "/api/auth/session") { auth.mode = "locked"; auth.keys = 1; auth.current = { id: 1, name: "Chrome" }; return json(res, 201, { id: 1, name: "Chrome on macOS", issued: true, key: "K7M2Q-9XH4T-R3WZP-6NBVA" }); }
  if (u.pathname === "/api/settings" && m === "GET") return json(res, 200, settings());
  if (u.pathname === "/api/settings" && m === "POST") { const b = await body(req);
    if (b.zigbee_channel !== undefined) {
      const st = moveNow().state;
      if (st === "announced" || st === "moving" || (zbSurvey && Date.now() - zbSurvey < 12000)) return json(res, 409, { error: "a channel move or survey is in progress" });
      if (b.zigbee_channel !== zbChannel) zbMove = { at: Date.now(), from: zbChannel, to: b.zigbee_channel };
    }
    if (b.antenna !== undefined) {
      if (!["none", "xiao", "xiao_external"].includes(b.antenna)) return json(res, 400, { error: "antenna must be none, xiao or xiao_external" });
      if (b.antenna !== "none" && thermalCfg.gpio === 3) return json(res, 409, { error: "the overheat sensor is on GPIO 3, which this board's antenna switch needs" });
      antenna = b.antenna;
    }
    if (b.time_zone !== undefined) timeZone = b.time_zone;
    if (b.location !== undefined) location = b.location;
    if (b.thermal) thermalCfg = { ...thermalCfg, ...b.thermal, adc_pins: thermalCfg.adc_pins }; return json(res, 200, { ...settings(), transition_ms: b.transition_ms ?? 800,
      ...(b.name !== undefined ? { name: b.name, hostname: (b.name || "living-room-hub").toLowerCase().replace(/[^a-z0-9]+/g, "-") } : {}) }); }
  if (u.pathname === "/api/matter") return json(res, 200, { running: true, fabrics: 3,
    fabric_list: [{ index: 1, vendor_id: "0x1349", label: "Home", ours: false }, { index: 2, vendor_id: "0x1384", label: "", ours: false }, { index: 3, vendor_id: "0xFFF1", label: "Elixcon Light Hub lamps", ours: true }],
    window_open: true, groups: 2, group_list: [], ...matterDevices(), manual_code: "34970112332", qr_code: "MT:Y.K9042C00KA0648G00",
    controller: { running: true, fabric_index: 3, fabric_error: "", node_id: "E0B853D7E2D7B9E5",
      nodes: [{ node_id: "80106DE83124FF1E", lamps: 1, online: true, subscribed: true, drops: 0, reports: 12, last_seen_s_ago: 20, down_s: 0, last_error: "" }],
      pairing: pairingNow() } });
  if (u.pathname === "/api/matter/window") return json(res, 200, { ok: true });
  if (u.pathname === "/api/matter/pair" && m === "GET") return json(res, 200, pairingNow());
  if (u.pathname === "/api/matter/lamps/pair" && m === "POST") {
    const code = String((await body(req)).code ?? "").replace(/[\s-]/g, "");
    if (!/^(\d{11}|\d{21}|MT:.+)$/.test(code)) return json(res, 400, { error: "that is not a Matter pairing code" });
    if (pairingNow().state === "running") return json(res, 409, { error: "a pairing is already running" });
    if (["fetching", "serving"].includes(zotaStatus().state)) return json(res, 409, { error: "a Zigbee device is getting new firmware right now - pair when it is done, or some seconds after cancelling it" });
    /* A code ending in 0 stands for a device that is not in pairing mode. */
    pairing = { state: "running", step: "find", error: "", node_id: "", lamps: 0, s_ago: 0, started: Date.now() };
    if (code.endsWith("0")) pairing = { ...pairing, state: "failed", step: "failed", error: "no device in pairing mode with that code was found on the network" };
    return json(res, 202, { ok: true });
  }
  if (p[0] === "api" && p[1] === "matter" && p[2] === "nodes" && p[4] === "rescan") return json(res, 202, { ok: true });
  if (u.pathname === "/mock/ap") { wifiMode = "ap"; return json(res, 200, { ok: true }); }
  /* The hotspot from ten presses, on a coordinator that has keys. */
  if (u.pathname === "/mock/ap_keys") { wifiMode = "ap"; pressedHotspot = true; Object.assign(auth, { mode: "setup", keys: 1, needs_key: true, current: null }); return json(res, 200, { ok: true }); }
  if (u.pathname === "/api/wifi/test" && m === "POST") {
    if (wifiMode !== "ap") return json(res, 409, { error: "a network can only be checked from the setup hotspot" });
    const b = await body(req); wifiCheck = { ssid: b.ssid, password: b.password, at: Date.now() }; return json(res, 202, { ok: true });
  }
  if (u.pathname === "/api/wifi/test") return json(res, 200, wifiCheckState());
  if (u.pathname === "/api/wifi" && m === "POST") return json(res, 200, { ok: true });
  if (u.pathname === "/api/wifi" && m === "DELETE") return json(res, 200, { ok: true });
  if (u.pathname === "/api/factory_reset" && m === "POST") return json(res, 200, { ok: true });
  if (u.pathname === "/api/wifi/scan") return json(res, 200, { networks: [{ ssid: "elixcon", rssi: -61, channel: 6, second: null, open: false },
    { ssid: "elixcon", rssi: -79, channel: 13, second: null, open: false }, { ssid: "Guest", rssi: -75, channel: 11, second: null, open: true },
    { ssid: "FRITZ!Box 7590 XY", rssi: -83, channel: 1, second: "above", open: false }] });
  if (u.pathname === "/api/zigbee/scan" && m === "POST") {
    if (zbSurvey && Date.now() - zbSurvey < 12000) return json(res, 409, { error: "the Zigbee network is not up, or a channel move or survey is in progress" });
    zbSurvey = Date.now(); return json(res, 202, { ok: true });
  }
  if (u.pathname === "/api/zigbee/scan") return json(res, 200, surveyNow());
  if (u.pathname === "/api/permit_join") { permit = Date.now() + (await body(req)).duration * 1000; return json(res, 202, { ok: true }); }
  if (p[0] === "api" && p[1] === "devices") {
    const ieee = p[2], e = findEp(ieee, p[4]);
    if (p[3] === "wifi" && m === "POST") {
      /* A Light Node asked to open Wi-Fi: on it a moment later, as after its restart. */
      const c = devices.find((x) => x.ieee === ieee)?.endpoints.find((x) => x.features.includes("node"));
      if (!c) return json(res, 409, { error: "this light does not support that" });
      setTimeout(() => { c.node_wifi = "station"; c.node_ip = "192.168.1.77"; }, 3000);
      return json(res, 202, { ok: true });
    }
    if (p[3] === "ep" && p[5] === "curves") {
      const k = `${ieee}/${p[4]}`;
      if (m === "GET") return json(res, 200, { level: curves[k]?.level ?? null, chroma: curves[k]?.chroma ?? null, input_pct: e?.input_pct ?? null });
      const b = await body(req); curves[k] = b; if (e) e.curves = { level: !!b.level, chroma: !!b.chroma }; return json(res, 200, { ok: true });
    }
    if (p[3] === "ep" && p[5] === "matter" && m === "POST") {
      if (!e) return json(res, 404, { error: "unknown endpoint" });
      const b = await body(req);
      if (typeof b.expose !== "boolean") return json(res, 400, { error: "expose must be true or false" });
      if (b.expose) e.matter = true; else delete e.matter;
      return json(res, 200, { expose: b.expose });
    }
    if (p[3] === "ep" && e) {
      const b = await body(req);
      if (p[5] === "onoff") e.on = b.state === "toggle" ? !e.on : b.state === "on";
      if (p[5] === "level") { e.on = true; if (e.curves.level) { e.input_pct = b.pct; e.brightness_pct = Math.round(b.pct * 0.6); } else e.brightness_pct = b.pct; }
      if (p[5] === "color_temp") { e.kelvin = b.kelvin; e.color_mode = "color_temp"; if ("gradient" in e) e.gradient = null; }
      if (p[5] === "color") { e.hue = b.hue; e.sat = b.sat; e.color_mode = "color"; if ("gradient" in e) e.gradient = null; }
      if (p[5] === "gradient") {
        /* As zb_coordinator.c has it: pending until the lamp is read back, then shown -
         * or, for a lamp that only lists the cluster, not taken. One colour is a colour. */
        if (!Array.isArray(b.colors) || b.colors.length < 1 || b.colors.length > 5) return json(res, 400, { error: "colors must be a list of 1 to 5 colours" });
        if (!e.features.includes("gradient") && b.colors.length > 1) return json(res, 409, { error: "this light does not support that" });
        e.hue = b.colors[0].hue; e.sat = b.colors[0].sat; e.color_mode = "color";
        if (b.colors.length === 1) e.gradient = null;
        else {
          const g = e.gradient = { colors: b.colors, state: devices.find((x) => x.ieee === ieee)?.source === "gpio" ? "shown" : "pending" };
          if (g.state === "pending") setTimeout(() => { if (e.gradient === g) g.state = e.no_gradient ? "not_taken" : "shown"; }, 1500);
        }
      }
      if (p[5] === "effect") {
        /* As zb_coordinator.c reads it back: a strip of ours runs it at once, a Hue lamp
         * says so after a read; the bulb that lists the cluster runs a candle and no aurora. */
        if (!e.effects?.length || (b.effect !== "none" && !e.effects.includes(b.effect))) return json(res, 409, { error: "this light does not run that effect" });
        const wiredStrip = devices.find((x) => x.ieee === ieee)?.source === "gpio";
        if (b.effect === "none") e.effect = wiredStrip ? null : { name: "none", speed: 0, state: "pending" };
        else e.effect = { name: b.effect, speed: b.speed ?? 128, ...(wiredStrip ? {} : { state: "pending" }) };
        const fx = e.effect;
        if (fx?.state === "pending") setTimeout(() => { if (e.effect === fx) e.effect = fx.name === "none" ? null : { ...fx, state: "shown" }; }, 1500);
      }
      return json(res, 202, { ok: true });
    }
    if (m === "PATCH") { const d = devices.find((x) => x.ieee === ieee); const b = await body(req); if (d && b.name !== undefined) d.name = b.name; if (d?.all_channels !== undefined && b.all_channels !== undefined) d.all_channels = b.all_channels; return json(res, 200, { ok: true }); }
    if (m === "DELETE") { const i = devices.findIndex((x) => x.ieee === ieee); if (i >= 0) devices.splice(i, 1); return json(res, 200, { ok: true }); }
  }
  if (p[0] === "api" && p[1] === "groups") {
    if (!p[2] && m === "POST") { const g = { id: Math.max(0, ...groups.map((x) => x.id)) + 1, name: (await body(req)).name, members: [], on: null, brightness_pct: null, turn_on: "last", adaptive: alOff() }; groups.push(g); return json(res, 201, { id: g.id }); }
    const g = groups.find((x) => x.id === Number(p[2])); if (!g) return json(res, 404, { error: "no such group" });
    const level = (pct) => { g.brightness_pct = pct; for (const mm of g.members) { const e = findEp(mm.ieee, mm.ep); if (e && mm.brightness) { e.on = true; e.brightness_pct = pct; e.input_pct = pct; } } };
    if (p[3] === "onoff") { const b = await body(req); if (b.state !== "on") endAdaptive(g); for (const mm of g.members) { const e = findEp(mm.ieee, mm.ep); if (e) e.on = b.state === "on"; } return json(res, 202, { ok: true }); }
    if (p[3] === "level") { endAdaptive(g); level((await body(req)).pct); return json(res, 202, { ok: true }); }
    if (p[3] === "adaptive") {
      /* On when "state" is absent: the page's button sends {}. */
      if ((await body(req)).state === "off") { endAdaptive(g); return json(res, 202, { ok: true }); }
      if (g.adaptive.expose === "off") return json(res, 409, { error: "Adaptive Lighting is off for this room" });
      g.adaptive = { ...g.adaptive, active: true, reason: "on" }; level(Math.round(adaptiveNow().adaptive_now.pct));
      return json(res, 202, { ok: true });
    }
    if (p[3] === "day") {
      if (m === "POST") { const err = mergeDay(await body(req), timeZone); if (err) return json(res, 400, { error: err }); }
      const a = adaptiveNow();
      return json(res, 200, { day: dayOut(), time_utc: a.time_utc, sun: a.sun, time_zone: a.time_zone, now: a.adaptive_now });
    }
    if (p[3] === "members" && m === "POST") { const b = await body(req); const d = devices.find((x) => x.ieee === b.ieee); const e = findEp(b.ieee, b.ep); g.members.push({ ieee: b.ieee, ep: b.ep, name: d.name, online: d.online, brightness: e.features.includes("brightness"), on: e.on, brightness_pct: e.brightness_pct }); return json(res, 200, { ok: true }); }
    if (p[3] === "members" && m === "DELETE") { g.members = g.members.filter((x) => !(x.ieee === p[4] && x.ep === Number(p[5]))); return json(res, 200, { ok: true }); }
    if (m === "PATCH") { const b = await body(req);
      if (b.name !== undefined) g.name = b.name;
      if (b.turn_on !== undefined) g.turn_on = b.turn_on;
      if (b.adaptive !== undefined) { if (b.adaptive === "off") endAdaptive(g); g.adaptive.expose = b.adaptive; }
      return json(res, 200, { ok: true }); }
    if (m === "DELETE") { groups.splice(groups.indexOf(g), 1); return json(res, 200, { ok: true }); }
  }
  if (p[0] === "api" && p[1] === "lights") {
    if (!p[2] && m === "POST") { const id = Math.max(0, ...devices.filter((d) => d.source === "gpio").map((d) => d.id)) + 1; const d = wired(id, (await body(req)).name, null); devices.push(d); return json(res, 201, { id, ieee: d.ieee, ep: 1 }); }
    const d = devices.find((x) => x.source === "gpio" && x.id === Number(p[2])); if (!d) return json(res, 404, { error: "unknown light" });
    if (p[3] === "compare" && m === "POST") {
      await body(req);
      if (d.kind !== "strip" || !d.rgbw) return json(res, 409, { error: "only an RGBW LED strip is calibrated" });
      return json(res, 202, { ok: true });
    }
    if (m === "PATCH") {
      const b = await body(req);
      if (b.gpio === 9) return json(res, 400, { error: "that pin is watched for the failsafe unlock, so it cannot drive a light" });
      if (b.gpio != null && buttons.some((x) => x.gpio === b.gpio)) return json(res, 409, { error: "a button already uses that pin" });
      if (b.pwm_hz != null && (b.pwm_hz < 100 || b.pwm_hz > 19531)) return json(res, 400, { error: "pwm_hz must be 100-19531" });
      const next = { ...d, ...b };
      if (next.warm_kelvin >= next.cold_kelvin) return json(res, 400, { error: "the warm white has to be warmer - fewer kelvin - than the cold white" });
      if (b.first_led != null && (b.first_led < 0 || b.first_led >= next.pixels)) return json(res, 400, { error: "first_led must be one of the strip's LEDs, from 0" });
      if (b.rainbow_pct != null && !(b.rainbow_pct >= 1 && b.rainbow_pct <= 100)) return json(res, 400, { error: "rainbow_pct must be 1-100" });
      if (b.calibration) b.calibration = { ...d.calibration, ...b.calibration };
      if ((next.kind === "cwww" || next.kind === "cwnwww") && next.gpio != null && next.gpio === next.gpio_warm) return json(res, 400, { error: "the cold and warm white need two different pins" });
      if (next.kind === "cwnwww" && (next.neutral_kelvin <= next.warm_kelvin || next.neutral_kelvin >= next.cold_kelvin)) return json(res, 400, { error: "the neutral white has to lie between the warm and the cold white" });
      if (b.mix_curves) b.mix_curves = { ...d.mix_curves, ...b.mix_curves };
      Object.assign(d, b); refreshWired(d); return json(res, 200, { ok: true });
    }
  }
  if (p[0] === "api" && p[1] === "buttons") {
    if (!p[2] && m === "POST") { const b = { id: buttons.length + 1, name: (await body(req)).name, source: "gpio", ieee: null, ep: null, key: null, gpio: null, inverted: true, pull: "up", pressed: null, level: null, last_event_ms: null, events: { short: [], long: [], double: [], triple: [] } }; buttons.push(b); return json(res, 201, b); }
    const b = buttons.find((x) => x.id === Number(p[2])); if (!b) return json(res, 404, { error: "no such button" });
    if (p[3] === "test") {
      /* A sensor's rules that wait show as waiting, so the page's countdown has something to count. */
      const ev = (await body(req)).event, waits = (b.events[ev] || []).filter((r) => r.delay);
      if (b.source === "sensor") b.delayed = waits.length ? { count: waits.length, next_ms: Math.min(...waits.map((r) => r.delay)) * 1000 } : null;
      return json(res, 202, { ok: true });
    }
    if (m === "PATCH") {
      const patch = await body(req);
      if (patch.source === "sensor" && b.source !== "sensor") Object.assign(b, { key: null, gpio: null, clear_s: 120, occupied: null, clear_in_ms: 120000, delayed: null, events: { motion: [], clear: [] } });
      Object.assign(b, patch); return json(res, 200, { ok: true });
    }
    if (m === "DELETE") { buttons.splice(buttons.indexOf(b), 1); return json(res, 200, { ok: true }); }
  }
  if (u.pathname === "/api/zigbee/ota" && m === "GET") return json(res, 200, zotaStatus());
  if (["/api/zigbee/ota/url", "/api/zigbee/ota/stream"].includes(u.pathname) && pairingNow().state === "running")
    return json(res, 409, { error: "a Matter device is being paired right now; try again when that is done" });
  if (u.pathname === "/api/zigbee/ota/url" && m === "POST") {
    const b = await body(req);
    zota.source = "url"; zota.fetching = true; zota.error = null; zota.target = b.ieee ?? null; zota.transfer = null;
    setTimeout(() => {
      zota.fetching = false;
      zota.image = { manufacturer_code: b.manufacturer_code ?? 0x100b, image_type: b.image_type ?? 0x10f, file_version: b.file_version ?? 0x01001a02, stack_version: 2, size: b.file_size ?? 300000, header: "Mock URL stream" };
      if (b.ieee) {
        const d = devices.find((x) => x.ieee === b.ieee);
        if (d?.ota) zota.transfer = { ieee: b.ieee, short_addr: d.short_addr, from_version: d.ota.file_version, to_version: zota.image.file_version, offset: 0, size: zota.image.size, started: Date.now(), status: null };
      }
    }, 1500);
    return json(res, 202, zotaStatus());
  }
  if (u.pathname === "/api/zigbee/ota/stream" && m === "POST") {
    const b = await body(req);
    const buf = Buffer.from(b.header_b64 || "", "base64");
    if (buf.length < 56 || buf.readUInt32LE(0) !== 0x0beef11e) return json(res, 400, { error: "not a Zigbee OTA header" });
    zota.source = "push"; zota.fetching = false; zota.error = null; zota.target = b.ieee ?? null; zota.transfer = null;
    zota.image = { manufacturer_code: buf.readUInt16LE(10), image_type: buf.readUInt16LE(12), file_version: buf.readUInt32LE(14), stack_version: 2, size: buf.readUInt32LE(52),
      header: buf.subarray(20, 52).toString("latin1").replace(/\0.*$/s, "") };
    return json(res, 200, zotaStatus());
  }
  if (u.pathname === "/api/zigbee/ota/chunk" && m === "POST") {
    await rawBody(req);
    return json(res, 200, zotaStatus());
  }
  if (u.pathname === "/api/zigbee/ota/image" && m === "DELETE") { zota.image = null; zota.source = null; zota.fetching = false; zota.transfer = null; zota.target = null; return json(res, 200, { ok: true }); }
  if (u.pathname === "/api/zigbee/ota/target") { zota.target = (await body(req)).ieee ?? null; return json(res, 200, zotaStatus()); }
  if (u.pathname === "/api/zigbee/ota/notify") {
    const b = await body(req);
    if (b.ieee) {
      if (!zota.image) return json(res, 409, { error: "no image is stored" });
      zota.target = b.ieee;
      const d = devices.find((x) => x.ieee === b.ieee);
      /* The device asks a few seconds later, and gets it if it matches. */
      setTimeout(() => {
        zota.queries++;
        const ok = d?.ota && zota.target === b.ieee && d.ota.manufacturer_code === zota.image?.manufacturer_code && d.ota.image_type === zota.image?.image_type;
        zota.last_query = { ieee: b.ieee, short_addr: d?.short_addr ?? 0, manufacturer_code: d?.ota?.manufacturer_code ?? 0, image_type: d?.ota?.image_type ?? 0, file_version: d?.ota?.file_version ?? 0, s_ago: 0, answer: ok ? "image offered" : "the image is for another manufacturer or model" };
        if (ok) zota.transfer = { ieee: b.ieee, short_addr: d.short_addr, from_version: d.ota.file_version, to_version: zota.image.file_version, offset: 0, size: zota.image.size, started: Date.now(), status: null };
        else zota.refused++;
      }, 4000);
    }
    return json(res, 202, zotaStatus());
  }
  if (u.pathname === "/api/zigbee/ota/ask") {
    const asked = (await body(req)).ieee;
    const d = devices.find((x) => x.ieee === asked);
    if (!d) return json(res, 404, { error: "unknown device" });
    setTimeout(() => {
      if (!d.ota) return;
      d.ota.queried_s_ago = 0;
      if (d.ota.manufacturer_code == null && d.ieee === devices[0].ieee) Object.assign(d.ota, { manufacturer_code: 0x100b, image_type: 0x10f, file_version: 0x01001502 });
      if (d.ota.manufacturer_code == null && d.ieee === "0xec1bbdfffe397735") Object.assign(d.ota, { ep: 1, manufacturer_code: 0x117c, image_type: 0x11c4, file_version: 0x00010012 });
    }, sleepy(d) ? 8000 : 2000);
    return json(res, 202, zotaStatus());
  }
  if (u.pathname === "/api/updater/image") { await rawBody(req); return json(res, 200, { ok: true }); }
  /* The configuration file: a small one in the real shape, secrets as asked. */
  if (u.pathname === "/api/backup") {
    const omit = (u.searchParams.get("omit") ?? "").split(",").filter(Boolean);
    if (omit.some((x) => x !== "wifi" && x !== "auth")) return json(res, 400, { error: "omit takes wifi and auth" });
    const rows = (v, n, size) => { const b = Buffer.alloc(8 + n * size); b.writeUInt32LE(v, 0); b.writeUInt16LE(n, 4); return b.toString("base64"); };
    const lines = [{ key: "name", type: "str", value: "Living Room Hub" }, { key: "trans_ds", type: "u16", value: 8 }];
    if (!omit.includes("wifi")) lines.push({ key: "wifi_ssid", type: "str", value: "Home" }, { key: "wifi_pass", type: "str", value: "secret" });
    if (!omit.includes("auth")) lines.push({ key: "auth", type: "blob", value: rows(1, 2, 68) });
    lines.push({ key: "devices", type: "blob", value: rows(2, devices.length, 256) }, { key: "groups", type: "blob", value: rows(1, groups.length, 184) });
    const head = { format: "elixcon-config", v: 1, firmware: "mock", name: "Living Room Hub", hostname: "living-room-hub",
      ieee: status().zigbee.ieee, pan_id: status().zigbee.pan_id, ext_pan_id: "404ccafffe42c504", created: Math.floor(Date.now() / 1000), omitted: omit };
    res.writeHead(200, { "Content-Type": "application/x-ndjson", "Content-Disposition": 'attachment; filename="living-room-hub-config.jsonl"' });
    return res.end([head, ...lines, { end: true, entries: lines.length }].map((o) => JSON.stringify(o)).join("\n") + "\n");
  }
  if (u.pathname === "/api/restore" && m === "POST") {
    const text = String(await rawBody(req));
    if (!text.startsWith('{"format":"elixcon-config"')) return json(res, 400, { error: "this is not a configuration file" });
    const keep = (u.searchParams.get("keep") ?? "").split(",").filter(Boolean);
    return json(res, 200, { ok: true, addresses_kept: true, entries: text.trim().split("\n").length - 2, skipped: 0, wifi: !keep.includes("wifi"), auth: !keep.includes("auth") });
  }
  if (u.pathname === "/api/updater/run") { setTimeout(() => { zota.layout = "current"; }, 5000); return json(res, 202, { ok: true }); }
  if (u.pathname === "/mock/press") { seq++; remotes.unshift({ seq, ieee: devices[3].ieee, ep: 1, key: 1, event: "click", ago_ms: 0, name: "Hue button" }); return json(res, 200, { ok: true }); }
  json(res, 404, { error: "not found" });
}).listen(Number(process.env.MOCK_PORT) || 8765, function () { console.log(`mock on ${this.address().port}`); });
