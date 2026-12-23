/* The JSON the coordinator sends. Field names are the C side's; see
 * http_server.c's *_to_json functions. */

import type { MixCurvesJson } from "./mix.ts";

export type Feature = "onoff" | "brightness" | "color_temp" | "color" | "switch" | "scroll" | "hue_buttons" | "motion" | "node" | "gradient"
  | "effects";

/* gradient.h's effects, by their API names. */
export type EffectName = "rainbow" | "aurora" | "candle" | "fireplace" | "sparkle" | "opal" | "glisten" | "underwater"
  | "cosmos" | "sunbeam" | "enchant";

export interface Endpoint {
  ep: number;
  /* A Light Node's control endpoint: what its Wi-Fi is doing. */
  node_wifi?: "off" | "joining" | "station" | "hotspot";
  node_ip?: string | null;
  device_id: number;
  features: Feature[];
  on: boolean | null;
  brightness_pct: number | null;
  kelvin: number | null;
  min_kelvin: number | null;
  max_kelvin: number | null;
  hue: number | null;
  sat: number | null;
  color_mode: "color_temp" | "color" | null;
  curves: { level: boolean; chroma: boolean };
  /* A strip that may show a gradient (feature "gradient"): its colours from its
   * start to its end, two or more, and whether the lamp has said it shows them -
   * "not_taken" is one that was sent it and reports none. Null while it shows
   * one colour. */
  gradient?: { colors: { hue: number; sat: number }[]; state: "pending" | "shown" | "not_taken" } | null;
  /* A light that may run effects (feature "effects"): the ones it offers, and
   * the one it runs or has been sent, its speed 0-255 and - on the hub -
   * whether the lamp has said it runs it. A pending "none" is one being ended.
   * Null while it runs none. */
  effects?: EffectName[];
  effect?: { name: EffectName | "none"; speed: number; state?: "pending" | "shown" | "not_taken" } | null;
  input_pct: number | null;
  /* A motion sensor: whether it has been heard saying "unoccupied" itself,
   * which decides what its no-motion time is counted from. */
  reports_clear?: boolean;
  /* Shown in Matter on its own, besides its rooms (POST .../ep/{ep}/matter).
   * Absent is off, the default. */
  matter?: boolean;
  /* Matter Generic Switch metadata (when source === "matter" && features includes "switch"). */
  switch_label?: string;
  switch_multi_press_max?: number;
  switch_feature_map?: number;
}

/* An end device's parent, from the coordinator's own neighbour table
 * ("table", looked at every five minutes) or a router's ("router", every
 * hour).
 * `lqi` is the parent's reading of the link; `timeout_s` how long the
 * coordinator keeps its own child without hearing from it, and
 * `timeout_left_s` how much of that is left. */
export interface DeviceParent {
  coordinator: boolean;
  short_addr: number;
  ieee: string | null;
  source: "table" | "router";
  lqi: number | null;
  changed_s_ago: number;
  timeout_s?: number;
  timeout_left_s?: number;
}

export interface Device {
  ieee: string;
  /* null for a row restored from another network's backup, until it joins. */
  short_addr: number | null;
  name: string;
  manufacturer: string;
  model: string;
  online: boolean;
  last_seen_s_ago: number;
  lqa: number | null;
  /* The receiving side, from frames the device itself sent: the last one's
   * RSSI in dBm (the last hop's), how many arrived, how many of its sequence
   * numbers never did. A sleepy remote gets no lqa - it is never in the
   * neighbour table - so this is the only link reading it has. `child` is
   * whether it hangs off the coordinator itself; null until looked. */
  rssi?: number | null;
  frames_heard?: number;
  frames_missed?: number;
  child?: boolean | null;
  /* Whether it has sent to a group since the coordinator started, and - for an
   * end device - what it hangs off. A group-casting remote that is a lamp's
   * child reaches the coordinator as that lamp's one unacknowledged broadcast
   * per press, so the two together say whether its presses can go missing. */
  groupcast?: boolean;
  parent?: DeviceParent | null;
  /* What its OTA Upgrade client said it runs; null for a wired light only.
   * Fields stay null until the device has said since the coordinator started:
   * a lamp at interrogation or when asked, a remote only when it asks for
   * firmware - which it does when woken after /api/zigbee/ota/ask. */
  ota?: DeviceOta | null;
  endpoints: Endpoint[];
  /* "gpio" is a light wired to a pin of the board; the rest are its wiring.
   * "matter" is one light of a Matter device paired to this box. */
  source?: "zigbee" | "gpio" | "matter";
  id?: number;
  kind?: LightKind;
  /* The only pin of an on/off or dimmable light, the cold white of a tunable white one. */
  gpio?: number | null;
  gpio_warm?: number | null;
  active_low?: boolean;
  power_on?: PowerOn;
  pwm_hz?: number;
  /* Where in the PWM period a driven dimmable or tunable white light starts, in
   * degrees: lights sharing a frequency are spread apart. Null while it is not driven. */
  pwm_phase?: number | null;
  cold_kelvin?: number;
  warm_kelvin?: number;
  mix?: LightMix;
  /* A three-channel tunable white light's neutral white. */
  gpio_neutral?: number | null;
  neutral_kelvin?: number;
  /* Mix "custom": one curve per channel over the light's colour temperatures
   * (lib/mix.ts); null for a channel with none. Kept whatever the mix. */
  mix_curves?: MixCurvesJson;
  /* An LED strip (kind "strip"): how many pixels, the order each takes its
   * colours in, whether it has a white LED, and whether a gradient's first
   * colour is at its far end. */
  pixels?: number;
  order?: StripOrder;
  rgbw?: boolean;
  reversed?: boolean;
  /* How a strip's colours lie along it: end to end, round a ring, or round a
   * ring both ways from the first LED; where on a ring the first colour is; its
   * white LED's colour temperature (RGBW); and the calibration of its red,
   * green and blue against that white, per cent. */
  layout?: StripLayout;
  first_led?: number;
  white_kelvin?: number;
  /* How much of the colour wheel its rainbow effect shows at once, 1-100 %. */
  rainbow_pct?: number;
  calibration?: { red: number; green: number; blue: number };
  /* A wired light held off by the overheat protection: switching on is refused. */
  held?: boolean;
  /* A Matter lamp: the device it is on (a hex string - it does not fit a JS
   * number), its endpoint there, and what the device says it is. `verified`
   * is whether its certificate was checked, which it never is yet. After a
   * Matter reset the lamp is still listed, but `needs_pairing`. */
  node_id?: string;
  remote_ep?: number;
  vendor_id?: number;
  product_id?: number;
  bridged?: boolean;
  thread?: boolean;
  verified?: boolean;
  icd?: boolean;
  needs_pairing?: boolean;
  /* A Matter wheel with channels (IKEA BILRESA): whether the others act as the
   * first. Absent on any other device. */
  all_channels?: boolean;
}

export interface DeviceOta {
  protocol?: "zigbee" | "matter";
  ep?: number | null;
  manufacturer_code?: number | null;
  image_type?: number | null;
  file_version?: number | null;
  hw_version: number | null;
  queried_s_ago: number | null;
  software_version?: number | null;
  software_version_string?: string | null;
  has_requestor?: boolean | null;
  update_possible?: boolean | null;
  update_state?: string | null;
  update_progress?: number | null;
  read_s_ago?: number | null;
}

/* The coordinator's one Zigbee device firmware stream and what is happening to it. */
export type ZbOtaState = "fetching" | "idle" | "ready" | "serving" | "stalled"
  | "finished" | "failed";

export interface ZbOtaStatus {
  state: ZbOtaState;
  /* Bytes of RAM the stream's buffer holds now; 0 while nothing is being sent. */
  ring?: number;
  buffered?: number;
  source?: "url" | "push" | null;
  image: { manufacturer_code: number; image_type: number; file_version: number; stack_version: number;
    size: number; header: string } | null;
  error: string | null;
  target: string | null;
  need_offset?: number | null;
  need_len?: number | null;
  fetches?: number;
  fetch_errors?: number;
  wait_responses?: number;
  transfer: { ieee: string; short_addr: number; from_version: number; to_version: number; device_version: number | null; offset: number;
    size: number; started_s_ago: number; progress_s_ago: number; status: number | null } | null;
  queries: number;
  refused: number;
  last_query: { ieee: string | null; short_addr: number; manufacturer_code: number; image_type: number;
    file_version: number; s_ago: number; answer: string } | null;
  /* Sleepy devices a notify is held for until they are next heard from. */
  waiting?: { ieee: string; s_left: number; notifies: number; last_s_ago: number }[];
  wake_notifies_sent?: number;
  wake_notifies_refused?: number;
  notifies_delivered?: number;
  notifies_undelivered?: number;
  last_notify?: { short_addr: number; status: number; s_ago: number } | null;
}

export type PowerOn = "off" | "on" | "last";
export type LightKind = "onoff" | "dim" | "cwww" | "cwnwww" | "strip";
export type StripOrder = "grb" | "rgb" | "brg" | "rbg" | "gbr" | "bgr";
export type StripLayout = "line" | "loop" | "mirrored";
export type LightMix = "constant" | "full" | "custom";

export interface GroupMember {
  ieee: string;
  ep: number;
  name: string;
  online: boolean;
  brightness: boolean;
  on: boolean | null;
  brightness_pct: number | null;
}

export type AdaptiveReason = "off" | "on" | "no_clock" | "no_location";
/* How a group offers Adaptive Lighting: not at all, as a Mode Select on its Matter
 * light, or as a second on/off light for Apple Home. */
export type AdaptiveExpose = "off" | "mode_select" | "endpoint";

/* What a Matter controller's "turn on" does to a room, dark or lit: back as it was, start
 * Adaptive Lighting (where the room offers it), or full brightness. */
export type TurnOn = "last" | "adaptive" | "full";

export interface AdaptiveStatus {
  expose: AdaptiveExpose;
  active: boolean;       /* the mode is running, including while it waits */
  reason: AdaptiveReason;
  pct: number | null;    /* what the sun says now; null without a clock or a location */
  offset_k: number | null;
}

export interface Group {
  id: number;
  name: string;
  members: GroupMember[];
  on: boolean | null;
  brightness_pct: number | null;
  turn_on?: TurnOn;
  adaptive?: AdaptiveStatus;
}

export type Gesture = "short" | "long" | "double" | "triple";
/* A motion sensor's two events, where a button has gestures. */
export type SensorEvent = "motion" | "clear";
export type When = "always" | "off" | "on" | "below" | "above" | "sun_down";
export type Action = "none" | "on" | "off" | "toggle" | "set" | "dim_up" | "dim_down" | "dim_cycle" | "adaptive" | "effect";
export type Pull = "none" | "up" | "down";
/* A push button springs back; a switch stays put, and every flip is one short press. */
export type InputKind = "button" | "switch";

/* A rule acts on a room (`group`) or on one light (`ieee` and `ep`, `group` 0).
 * `and` joins it to the rule above: it runs whenever that one does, and its own
 * condition is not read. */
export interface Rule {
  group: number;
  ieee?: string | null;
  ep?: number | null;
  and?: boolean;
  when: When;
  arg: number;
  do: Action;
  value: number;
  /* Seconds after the event; 0 or absent runs it at once. */
  delay?: number;
  /* do "effect": which, "none" to end one, and its speed 0-255, kept in
   * sixteen steps of 17. */
  effect?: EffectName | "none";
  speed?: number;
}

export type ButtonSource = "gpio" | "zigbee" | "sensor";

export interface ButtonDef {
  id: number;
  /* On a Light Node: the light it toggles when the hub cannot be reached. */
  fallback?: number | null;
  name: string;
  source: ButtonSource;
  ieee: string | null;
  ep: number | null;
  key: number | null;
  gpio: number | null;
  inverted: boolean;
  pull: Pull;
  input?: InputKind;
  pressed: boolean | null;
  level: number | null;
  last_event_ms: number | null;
  /* A sensor's events are "motion" and "clear"; everything else has gestures. */
  events: Partial<Record<Gesture | SensorEvent, Rule[]>>;
  /* A sensor: its no-motion time; whether motion has run its rules and the
   * no-motion ones are still to come (null until heard since the start); and
   * how long until they are due. */
  clear_s?: number;
  occupied?: boolean | null;
  clear_in_ms?: number | null;
  /* What the button's last event left waiting. */
  delayed?: { count: number; next_ms: number } | null;
}

export interface RemoteEvent {
  seq: number;
  ieee: string;
  ep: number;
  key: number;
  event: string;
  ago_ms: number;
  name?: string;
}

export interface WifiStatus {
  mode: "ap" | "sta";
  connected: boolean;
  ssid: string;
  ip: string;
  hostname: string;
  rssi: number;
  channel: number;
  weak_uplink: boolean;
  temporary_hotspot: boolean;
  home_ssid?: string;
  returns_in_s?: number;
}

/* A move of the Zigbee network to another channel: announced to the routers,
 * then the coordinator follows; `boot` when it was put back after a restart. */
export interface ChannelMove {
  state: "idle" | "announced" | "moving" | "moved" | "failed";
  from?: number;
  to?: number;
  boot?: boolean;
  s_ago?: number;
}

/* GET /api/zigbee/scan: the band as the coordinator's own radio measured it. */
export interface ChannelSurveyAnswer {
  state: "idle" | "running" | "done" | "failed";
  error: string | null;
  passes: number;
  s_ago: number | null;
  channels: { channel: number; dbm: number[] }[];
  networks: { channel: number; pan_id: number; ext_pan_id: string; permit_join: boolean }[];
}

export type ThreadOtaState = "fetching" | "idle" | "ready" | "serving" | "stalled"
  | "applying" | "finished" | "failed";

export interface ThreadOtaCandidate {
  vendor_id: number;
  product_id: number;
  software_version: number;
  software_version_string: string;
  file_size: number;
  ota_url: string;
  release_notes_url: string | null;
}

export interface ThreadOtaCheck {
  state: "idle" | "checking" | "done" | "error";
  node_id: string;
  available: boolean;
  error: string | null;
  candidate: ThreadOtaCandidate | null;
}

export interface ThreadOtaStatus {
  state: ThreadOtaState;
  ring?: number;
  buffered?: number;
  source?: "url" | "push" | null;
  image: {
    vendor_id: number;
    product_id: number;
    software_version: number;
    software_version_string: string;
    size: number;
    release_notes_url: string | null;
  } | null;
  error: string | null;
  target: string | null;
  need_offset?: number | null;
  need_len?: number | null;
  fetches?: number;
  fetch_errors?: number;
  wait_stalls?: number;
  send_retries?: number;
  send_error?: string | null;
  transfer: {
    node_id: string;
    from_version: number;
    to_version: number;
    to_version_string: string;
    device_version: number | null;
    device_version_string: string | null;
    offset: number;
    size: number;
    block_size: number;
    started_s_ago: number;
    progress_s_ago: number;
    status: number | null;
  } | null;
  check: ThreadOtaCheck | null;
  queries: number;
  refused: number;
  last_query: {
    node_id: string;
    vendor_id: number;
    product_id: number;
    software_version: number;
    s_ago: number;
    answer: string;
  } | null;
}

/* What a poll says of the Thread network; the rest comes with /api/matter. */
export interface ThreadPoll {
  running: boolean;
  ota?: ThreadOtaStatus | null;
}

export interface ThreadStatus extends ThreadPoll {
  role: string;
  channel: number;
  pan_id: string;
  network_name: string;
  child_count: number;
  srp_hosts: number;
  radio_mux?: Record<string, number | boolean>;
}

export interface Status {
  name: string;
  /* On a Light Node. */
  node?: { mode: string; paired: boolean; hub_down: boolean; window_left_s: number };
  wifi: WifiStatus;
  zigbee: {
    network_up: boolean;
    pan_id: number;
    channel: number;
    permit_join_remaining_s: number;
    ieee: string;
    radio: Record<string, number>;
    ota?: ZbOtaStatus;
    channel_move?: ChannelMove;
    /* On a Light Node: who it hangs off. */
    parent?: { short_addr: number; coordinator: boolean; lqi: number; rssi: number };
  };
  thread?: ThreadPoll;
  device_count: number;
  uptime_s: number;
  version: string;
  build: string;
  ota?: { partition: string; pending_verify: boolean; updater?: string | null;
    /* The updater image verifies; the coordinator hands no update to one that does not. */
    updater_valid?: boolean;
    updater_problem?: string | null;
    /* "old" while the flash still has the partition earlier versions kept Zigbee
     * device firmware in. The updater gives its KB to the coordinator's. */
    layout?: "current" | "old";
    layout_reclaim_kb?: number };
  heap?: { free: number; min_free: number; largest: number };
  thermal?: ThermalStatus;
  wled?: WledStatus;
}

/* What the WLED interface is doing: its pixels in order (the room's Hue colour
 * lamps), whether a client is streaming, and from where. */
export interface WledStatus {
  enabled: boolean;
  room: number | null;
  pixels: { ieee: string; ep: number }[];
  listening: boolean;
  live: boolean;
  /* A hand ended the stream; the client is ignored until it pauses. */
  override: boolean;
  /* The setting, and how many of the room's other lights the running stream
   * holds switched off. */
  others_off?: boolean;
  lights_off?: number;
  fps_in: number;
  source: string | null;
  protocol?: string;
  last_packet_s_ago?: number;
  packets: number;
  frames: number;
  sessions: number;
  last_end: "source" | "timeout" | "hand" | "failed" | null;
}

/* Overheat protection: "off" without a sensor; "hot" holds until release_c;
 * "fault" is a sensor that reads as broken, which holds the lights off too. */
export type ThermalState = "off" | "ok" | "hot" | "fault";
export interface ThermalStatus {
  state: ThermalState;
  temp_c: number | null;
  max_c: number | null;
  trip_c: number;
  release_c: number;
  trips: number;
  mv: number;
  held: boolean;
}
export interface ThermalConfig {
  gpio: number | null;
  b: number;
  r0_ohm: number;
  rs_ohm: number;
  ntc_to: "gnd" | "3v3";
  trip_c: number;
  /* Pins the sensor can be on: the chip's analog inputs. */
  adc_pins?: number[];
}

export type AuthMode = "locked" | "setup" | "open" | "failsafe";

export interface AuthState {
  mode: AuthMode;
  authorized: boolean;
  keys: number;
  failsafe_left_s: number;
  /* Let in by the setup hotspot alone: keys, firmware and a restore still want one. */
  needs_key?: boolean;
  current: { id: number; name: string } | null;
}

export interface AuthKey {
  id: number;
  kind: "api" | "browser";
  name: string;
  last_used_s_ago: number;
  current: boolean;
}

export interface Session {
  id: number;
  name: string;
  issued: boolean;
  key?: string;
}

export type MatterPairState = "idle" | "running" | "done" | "failed";

/* The box as a controller of Matter lamps: its own fabric, each paired device
 * with its subscription, and the pairing in progress. */
export interface MatterController {
  running: boolean;
  fabric_index: number;      /* 0 until the first pairing makes it */
  fabric_error: string;
  node_id: string;
  nodes: { node_id: string; lamps: number; remotes?: number; is_icd?: boolean; thread?: boolean; online: boolean; subscribed: boolean; drops: number;
    reports: number; last_seen_s_ago: number; down_s: number; last_error: string }[];
  pairing: MatterPairing;
}

/* The last Matter pairing or the one running; GET /api/matter/pair is this alone. */
export interface MatterPairing {
  state: MatterPairState;
  step: string;
  error: string;
  node_id: string;
  lamps: number;
  remotes?: number;
  /* 1 once the handshake failed and was started again. */
  retries?: number;
  s_ago: number;
  /* What went wrong, from the box's own log; not while one runs. */
  log?: string[];
}

/* A device endpoint the bridge shows on its own, as GET /api/matter has it. */
export interface MatterDevice {
  ieee: string;
  ep: number;
  /* A remote is one accessory; each of its buttons is a "switch" below it,
   * whose `remote` is the remote's endpoint. */
  kind: "light" | "switch" | "occupancy" | "remote";
  key?: number;
  remote?: number;
  button?: number;
  endpoint: number;
  reachable: number;
  writes: number;
  last_err: string;
}

export interface MatterStatus {
  running: boolean;
  fabrics: number;
  /* `ours` is this box's own fabric, for its Matter lamps - not a controller. */
  fabric_list: { index: number; vendor_id: string; label: string; ours?: boolean }[];
  window_open: boolean;
  groups: number;
  /* Device endpoints shown on their own, and how many asked for have none: a
   * sensor not set up yet, or no room left. */
  devices?: number;
  devices_skipped?: number;
  /* Some of those wait for the coordinator to have the memory for another. */
  devices_low_memory?: boolean;
  device_list?: MatterDevice[];
  manual_code: string;
  qr_code: string;
  controller?: MatterController;
  thread?: ThreadStatus;
}

export interface AdaptiveProfile {
  k_midnight: number;
  k_noon: number;
  k_base: number;
  pct_midnight: number;
  pct_noon: number;
  /* Limits on the sun's day, "HH:MM" in the coordinator's time zone or null. */
  sunrise?: { earliest: string | null; latest: string | null };
  sunset?: { earliest: string | null; latest: string | null };
  /* The shape's points between midnight (x 1) and noon (x 100), [x, value]. */
  pct_points?: [number, number][];
  k_points?: [number, number][];
  max_points?: number;
  offset_limit_k?: number;
  base_min_k?: number;
  base_max_k?: number;
}

/* GET and POST /api/groups/{id}/day: a room's Adaptive Lighting day. */
export interface RoomDay {
  day: AdaptiveProfile;
  /* Unix seconds; null until the coordinator's clock has been set over SNTP. */
  time_utc: number | null;
  /* The sun's day around now, and where this room's day puts its sunrise and
   * sunset (al_rise, al_set: moved into its limits). Null without a location. */
  sun: { rise: number; noon: number; set: number; polar: number; al_rise: number; al_set: number } | null;
  /* The zone the limits are read in; null until the page has sent one. */
  time_zone: { posix: string; name: string | null; offset_s: number } | null;
  /* What the room is sent now while it runs the mode, by the coordinator's own reckoning. */
  now: { pct: number; offset_k: number } | null;
}

/* The board's antenna switch (main/antenna.h). */
export type Antenna = "none" | "xiao" | "xiao_external";

export interface Settings {
  /* The build has /api/backup and /api/restore (CONFIG_ZBC_CONFIG_BACKUP);
   * absent from firmware older than them. */
  backup?: boolean;
  transition_ms: number;
  transition_max_ms: number;
  /* Wi-Fi dozes between beacons so the Zigbee radio can hear a remote. */
  wifi_sleep?: boolean;
  /* A light is left at its warmest white while it is switched off, so it does
   * not come back on cold. */
  warm_off?: boolean;
  /* Absent from firmware older than it. */
  antenna?: Antenna;
  /* The channel the Zigbee network is on; posting another moves it there. */
  zigbee_channel?: number;
  name: string;
  hostname: string;
  name_max_len: number;
  location?: { lat: number; lon: number } | null;
  /* Unix seconds; null until the coordinator's clock has been set over SNTP. */
  time_utc?: number | null;
  /* The sun's day around now. Where a room's day puts its sunrise and sunset is
   * that room's (RoomDay). */
  sun?: { rise: number; noon: number; set: number; polar: number } | null;
  /* The zone the limits are read in; null until the page has sent one. */
  time_zone?: { posix: string; name: string | null; offset_s: number } | null;
  thermal?: ThermalConfig;
  /* The WLED interface: one room's Hue colour lamps as a WLED strip. Absent
   * from a build without it (CONFIG_ZBC_WLED). */
  wled?: { enabled: boolean; room: number | null; others_off?: boolean };
}

export interface StateResponse {
  status: Status;
  devices: Device[];
  groups: Group[];
  buttons: ButtonDef[];
  remotes: RemoteEvent[];
  auth: AuthState;
  rev: string;
}

/* What `/api/state?rev=` answers when nothing has changed: the tables are
 * left out and the page keeps the ones it has. */
export interface StateUnchanged {
  status: Status;
  auth: AuthState;
  rev: string;
  unchanged: true;
}

/* And what it answers when the coordinator has no memory to spare for the rest:
 * while a Matter device is paired that may need Bluetooth, and while a Thread
 * device downloads firmware that the coordinator fetches itself. */
export interface StateUpdate {
  busy: "update";
  name: string;              /* "" when the device has none */
  node_id: string;
  to_version: number;
  to_version_string: string;
  offset: number;
  size: number;
}
export type StateBusy = { busy: "pairing" } | StateUpdate;
