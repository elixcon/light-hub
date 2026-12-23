# REST API

The web page uses the same REST API that scripts can use. Bodies are JSON.

Once the coordinator has a key, every route except the first three below needs `Authorization:
Bearer <key>` (or the browser's cookie) and answers `401 {"error":"locked"}` without it. See
[Access](access.md).

Whatever the access mode, a `POST`, `PATCH` or `DELETE` whose `Origin` header names another site
answers `403`: a browser sends one with every cross-site request, so another web page cannot change
anything here from a visitor's browser. Scripts and `curl` send no `Origin` and are not affected.

A caller without a key also has to use an address of the local network: an IP address, a name without
a dot, or one ending in `.local`, `.lan`, `.home`, `.home.arpa`, `.internal`, `.localdomain` or `.fritz.box`.
Any other `Host` gets `403`, since a page on the internet can point its own name at an address in your
network. With a key any name works, such as a reverse proxy's. A body has to come with a `Content-Length`:
one sent in chunks gets `411`.

## Examples

```sh
# Name the coordinator. The address follows the name, so it restarts and comes
# back at the hostname the response gives you: living-room-hub.local here.
curl -X POST http://zigbee.local/api/settings -d '{"name":"Living Room Hub"}'

curl -X POST http://zigbee.local/api/permit_join -d '{"duration":180}'
curl http://zigbee.local/api/devices
curl -X POST http://zigbee.local/api/devices/0x00124b0001abcdef/ep/1/onoff -d '{"state":"toggle"}'
curl -X POST http://zigbee.local/api/devices/0x00124b0001abcdef/ep/1/level -d '{"pct":30}'
curl -X POST http://zigbee.local/api/devices/0x00124b0001abcdef/ep/1/color -d '{"hue":280,"sat":90}'

curl -X POST http://zigbee.local/api/groups -d '{"name":"Living room"}'
curl -X POST http://zigbee.local/api/groups/1/members -d '{"ieee":"0x00124b0001abcdef","ep":1}'
curl -X POST http://zigbee.local/api/groups/1/level -d '{"pct":30}'

# Save the configuration, with or without the Wi-Fi password and the access
# keys, and give it back. The coordinator restarts to apply it.
curl -o zigbee-config.jsonl http://zigbee.local/api/backup
curl -o zigbee-config.jsonl 'http://zigbee.local/api/backup?omit=wifi,auth'
curl -X POST --data-binary @zigbee-config.jsonl 'http://zigbee.local/api/restore?keep=auth'
```

Examples for [curves](lighting.md#setting-curves-from-a-script) and
[buttons](buttons-and-remotes.md#setting-buttons-up-from-a-script) are on their own pages.

`{ieee}` is the 64-bit address as the API prints it, for example `0x00124b0001abcdef`. A [wired
light](wired-lights.md) has a synthetic address `0x025a42434c00` followed by its id in four hex
digits (endpoint 1), a paired Matter light uses `0x025a42434d00` + id, and a paired Matter remote
uses `0x025a42435200` + id (with each switch endpoint using its Matter endpoint number).

## How commands and state work

Every command answers `202`, and the lamp's own report decides the final state. A command to a
device that has stopped answering gets `503`.

Each endpoint in `/api/devices` has a `features` list (`onoff`, `brightness`, `color_temp`, `color`,
`gradient`, `effects`) and the lamp's physical `min_kelvin` and `max_kelvin`, so a client never has
to guess what a light can do. An endpoint with `gradient` also has a `gradient` member: `null`, or
its `colors` (`[{"hue","sat"}, ...]`, from the strip's start to its end) and a `state` of `pending`,
`shown` or `not_taken` (see [Gradients](lighting.md#gradients)). One with `effects` has `effects`,
the names of those it offers, and `effect`: `null` while it runs none, or its `name`, `speed` and
`state` as for a gradient. `"name":"none"` is an effect being ended (see
[Effects](lighting.md#effects)). With a level curve active, bind a slider to `input_pct`, not `brightness_pct` (see [Response
curves](lighting.md#setting-curves-from-a-script)). A remote's endpoint has `switch` and a motion
sensor's `motion`, with `reports_clear` saying whether the sensor reports the end of motion itself
(see [motion sensors](buttons-and-remotes.md#motion-sensors)). An endpoint shown in Matter on its
own has `"matter": true` (see [Matter](matter.md#devices-on-their-own)).

A group's `on` comes from its lights, so a light switched elsewhere still shows. For up to six
seconds after a command it is what the lights were told, and after that what they report. A light
that is out of reach does not keep its group on, and `on` is `null` while no light's state is known.
The group's `brightness_pct` is the value the group was last set to, because lamps settle a percent or two apart
and an average would never match the slider. A group `toggle` is decided once for the whole group,
not per light.

The web page polls `GET /api/state` instead of the separate routes, because `esp_http_server`
answers one request at a time and each request costs airtime the Zigbee network needs. `rev` names
the state the tables were built from; it changes with every restart, and its form is not fixed. Pass it back as `GET /api/state?rev=...`, and if nothing has
changed the answer is `{status, auth, rev, unchanged: true}` with no tables, which is what most
polls get. Its `status` is `/api/status` without the `CONFIG_ZBC_HEAP_WATCH` tables in `heap`, and with only
`running` and `ota` in `thread`: the rest is only on `/api/status`.

## Access

| Method | Path | Purpose |
|---|---|---|
| `GET` | `/api/auth` | no key needed: `mode` (`open`, `locked`, `failsafe`, `setup`), whether this caller is `authorized`, seconds left in the failsafe, and `needs_key`: over the setup hotspot, that this caller has no key and the coordinator wants one for keys, a restore and firmware |
| `POST` | `/api/auth/session` | no key needed: `{"key":"…"}` signs this browser in with a key; with no body while access is open, issues a new browser key (`issued`, `key`). Over the setup hotspot a coordinator that has keys issues none without one |
| `GET` | `/` | the web page |
| `GET` | `/api/auth/keys` | (this route and the two below want a key over the setup hotspot too, once there is one) every key: `id`, `kind`, `name`, `last_used_s_ago`, and which one is `current` |
| `POST` | `/api/auth/keys` | `{"name":"Home Assistant"}` creates an API key; the `key` is in this response only |
| `DELETE` | `/api/auth/keys/{id}` | revokes a key; answers the resulting `mode` |
| `POST` | `/api/auth/lock` | closes the failsafe window early |

## Devices and lights

| Method | Path | Purpose |
|---|---|---|
| `POST` | `/api/permit_join` | `{"duration":180}` opens the network for pairing, `0` closes it |
| `GET` | `/api/devices` | every known device with per-endpoint on/off state, plus `lqa`, `rssi`, `frames_heard`, `frames_missed` and `child` (see [Link counters](radio.md#link-counters)), and `ota`: for Zigbee devices, the `manufacturer_code`, `image_type`, `file_version` and `hw_version` its OTA client reported; for local Thread Matter devices, `{"protocol":"matter","software_version","software_version_string","hw_version","has_requestor","update_possible","update_state","update_progress","read_s_ago","queried_s_ago"}`; `null` for wired lights, Wi-Fi Matter devices and bridged lamps. `source` is `zigbee`, `gpio` or `matter`; a dimmable or tunable-white wired light has `pwm_phase` (degrees, `null` while not driven); a Matter lamp has `node_id` (hex), `remote_ep`, `vendor_id`, `product_id`, `bridged`, `thread`, `verified` and `needs_pairing`; a Matter remote has `node_id` (hex), `vendor_id`, `product_id`, `verified`, `icd`, `thread`, and switch endpoints with `features` (`switch`, plus `scroll` for scroll-wheel channels), `feature_map`, `positions`, `multi_press_max` and optional `label` |
| `POST` | `/api/devices/{ieee}/ep/{ep}/onoff` | `{"state":"on"\|"off"\|"toggle"}` |
| `POST` | `/api/devices/{ieee}/ep/{ep}/level` | `{"pct":30}`: brightness, 1-100 |
| `POST` | `/api/devices/{ieee}/ep/{ep}/color_temp` | `{"kelvin":2700}` |
| `POST` | `/api/devices/{ieee}/ep/{ep}/color` | `{"hue":280,"sat":90}`: degrees and percent |
| `POST` | `/api/devices/{ieee}/ep/{ep}/gradient` | `{"colors":[{"hue":28,"sat":88},{"kelvin":2700}, ...]}`: one to five colours along a strip, each a hue and saturation or a kelvin. One colour is a plain colour, which any colour lamp takes; more need the `gradient` feature, `409` without it |
| `POST` | `/api/devices/{ieee}/ep/{ep}/effect` | `{"effect":"aurora","speed":128}` starts one of the endpoint's `effects`, speed 0-255 (128 when left out); `{"effect":"none"}` ends it. `409` for an effect the light does not offer, `400` for a name nobody knows |
| `PATCH` | `/api/devices/{ieee}` | `{"name":"Desk lamp"}` and/or, for a BILRESA wheel, `{"all_channels":true\|false}`: whether its channels 2 and 3 [act as channel 1](buttons-and-remotes.md#bilresa-remotes-e2489-dual-button--e2490-scroll-wheel-matter-over-thread); `409` for any other device |
| `POST` | `/api/devices/{ieee}/wifi` | `{"minutes":15}`, optional: asks a [Light Node](light-node.md) to open Wi-Fi until that many minutes without a request. Answers `202`, and `409` for any other device. Its control endpoint then shows `node_wifi` (`off`, `joining`, `station` or `hotspot`) and `node_ip` |
| `DELETE` | `/api/devices/{ieee}` | asks a lamp to leave and forgets the device (a sleepy remote or sensor is only forgotten); a wired light gives its pin back; a Matter lamp is forgotten, and its device is told to forget the coordinator (RemoveFabric) when it was the device's last lamp. `500` when the change could not be stored: the device is gone until the next restart |
| `POST` | `/api/devices/{ieee}/ep/{ep}/matter` | `{"expose":true\|false}`: shows a Zigbee lamp, a remote's endpoint (one accessory, with a switch per button set up on it) or a motion sensor in Matter on its own, besides its rooms. Off by default, and taken at once. `409` for a wired light, a Matter lamp or an endpoint that is none of the three, `507` when there is no room left |
| `GET` | `/api/devices/{ieee}/ep/{ep}/curves` | this light's response curves |
| `POST` | `/api/devices/{ieee}/ep/{ep}/curves` | replaces them: `level` points, `chroma` stops; a `null` member clears that part |
| `DELETE` | `/api/devices/{ieee}/ep/{ep}/curves` | back to passing the brightness straight through |
| `POST` | `/api/lights` | `{"name":"Porch"}` creates a wired light, answers `id`, `ieee` and `ep` |
| `POST` | `/api/lights/{id}/compare` | for an RGBW strip's [calibration](wired-lights.md#calibration): `{"red":100,"green":92,"blue":105}` shows the white LED on the first half and the same white from red, green and blue at those values on the second, for five minutes or until any command to the light; `{"off":true}` ends it. Saving `calibration` ends it too. Answers `202`; `409` for any other light, a strip with no data pin, or while the overheat protection holds the lights off |
| `PATCH` | `/api/lights/{id}` | its wiring, any subset: `name`, `gpio`, `active_low`, `power_on` (`off`/`on`/`last`), `kind` (`onoff`/`dim`/`cwww`/`cwnwww`/`strip`), for an [LED strip](wired-lights.md#led-strips) `pixels` (1-300), `order` (`grb`/`rgb`/`brg`/`rbg`/`gbr`/`bgr`), `rgbw`, `reversed`, `layout` (`line`/`loop`/`mirrored`, see [rings](wired-lights.md#rings)), `first_led` (0 to `pixels` - 1, the LED a ring's first colour is at), `rainbow_pct` (1-100, how much of the colour wheel the [rainbow effect](wired-lights.md#rainbow) shows at once), `cold_kelvin` and `warm_kelvin` (its range), `white_kelvin` (an RGBW strip's white LED, 1000-10000) and `calibration` (`{"red","green","blue"}`, per cent 25-255, see [calibration](wired-lights.md#calibration)), `pwm_hz` (100-19531) for a dimmable or tunable-white light, and for tunable white `gpio_warm`, `cold_kelvin`, `warm_kelvin`, `mix` (`constant`/`full`/`custom`) and `mix_curves` (`{"cold"|"neutral"|"warm": {"points": [[x, y], ...]} \| null}`, x 1 = warm LEDs to 100 = cold, y percent, see [wired lights](wired-lights.md#mixing)), plus `gpio_neutral` and `neutral_kelvin` for three channels; switched and removed through `/api/devices` like any lamp |

## Rooms

Rooms are called groups in the API.

| Method | Path | Purpose |
|---|---|---|
| `GET` | `/api/groups` | every group, its lights and their state |
| `POST` | `/api/groups` | `{"name":"Living room"}` creates one, answers with its id |
| `PATCH` | `/api/groups/{id}` | `{"name":"Kitchen"}` and/or `{"adaptive":"off"\|"mode_select"\|"endpoint"}` (how Matter sees Adaptive Lighting; answers `restart_needed` when that takes a restart) and/or `{"turn_on":"last"\|"adaptive"\|"full"}` (what a Matter controller's "turn on" does to the room, dark or lit) |
| `DELETE` | `/api/groups/{id}` | deletes the group; the lights stay paired |
| `POST` | `/api/groups/{id}/members` | `{"ieee":"0x…","ep":1}` adds a light |
| `DELETE` | `/api/groups/{id}/members/{ieee}/{ep}` | removes a light |
| `POST` | `/api/groups/{id}/level` | `{"pct":30}`: brightness for the whole group |
| `POST` | `/api/groups/{id}/onoff` | `{"state":"on"\|"off"\|"toggle"}` |
| `POST` | `/api/groups/{id}/adaptive` | `{"state":"on"\|"off"}` starts or ends Adaptive Lighting for the group |
| `GET` | `/api/groups/{id}/day` | the room's Adaptive Lighting day: `day` (`k_midnight`, `k_noon`, `k_base`, `pct_midnight`, `pct_noon`, `sunrise` and `sunset` limits, `pct_points` / `k_points`, and the limits `offset_limit_k`, `base_min_k`, `base_max_k`, `max_points`; a room never set has the defaults below), `sun` (today's `rise`, `noon`, `set`, `polar`, and `al_rise` / `al_set`, where this room's limits put them; `null` without a location), `time_zone` (as in `/api/settings`), `now` (`pct` and `offset_k` the room is sent now while it runs the mode; `null` without a clock or a location) and `time_utc` |
| `POST` | `/api/groups/{id}/day` | any subset of `day`'s fields, onto the room's day: `{"k_midnight":-1500,"k_noon":500,"k_base":4000,"pct_midnight":20,"pct_noon":100}` (the defaults), `"sunrise"` and `"sunset"`, each `{"earliest":"HH:MM"\|null,"latest":"HH:MM"\|null}` (either key; `null` for the whole object clears both), local clock times that stretch the day and are refused (`400`) while there is no time zone (send `time_zone` to `/api/settings` first); and `"pct_points"` / `"k_points"`, up to 4 `[x, value]` pairs between the ends, x 2-99 ascending (1 is solar midnight, 50.5 sunrise and sunset, 100 noon), `[]` for the straight line. Answers like the `GET`; `404` for an unknown room |

## Buttons and remotes

| Method | Path | Purpose |
|---|---|---|
| `GET` | `/api/remotes` | the last few presses from any paired remote, for learning which key a button means, and the last decoded command `frames` |
| `GET` | `/api/buttons` | every button, its source, its rules and its live pin reading; each rule's `delay` in seconds; `delayed` (`count`, `next_ms`, or `null`) for what its last event left waiting; a sensor's `clear_s`, `occupied` (null until heard since the start) and `clear_in_ms` |
| `POST` | `/api/buttons` | `{"name":"Kitchen switch"}` creates one, answers with its id; `507` when there are `CONFIG_ZBC_MAX_BUTTONS` (32) |
| `PATCH` | `/api/buttons/{id}` | replaces the whole record: name, source (`gpio`, `zigbee` or `sensor`) and every gesture, or a sensor's `motion` and `clear` and its `clear_s` (30-3600); drops what the button had waiting (see [delayed actions](buttons-and-remotes.md#delayed-actions)); `507` when all buttons together would have more than `CONFIG_ZBC_BUTTON_POOL` (192) rules, with how many this one can have |
| `DELETE` | `/api/buttons/{id}` | deletes it and gives the pin back |
| `POST` | `/api/buttons/{id}/test` | `{"event":"short"\|"long"\|"double"\|"triple"}` runs a gesture with no finger on the pin; a long press takes `hold_ms`. A sensor takes `"motion"\|"clear"`, which runs those rules and leaves the sensor's state alone |

## Settings and system

| Method | Path | Purpose |
|---|---|---|
| `GET` | `/api/status` | Wi-Fi, Zigbee network, `thread` (with `CONFIG_ZBC_THREAD`: `running`, `network_name`, `channel`, `pan_id`, `role`, `child_count`, `srp_hosts`, `ota` for [Thread device firmware](thread-device-updates.md), and `radio_mux` Multi-PAN stats), permit-join countdown, uptime, `reset_reason` (`panic`, `task_wdt`, `brownout`, `software`, `power_on`, `usb`…), `last_crash` (null, or where the last crash was: see [development](development.md#after-a-crash)), radio counters, free heap, `thermal` (`state` `off`/`ok`/`hot`/`fault`, `temp_c`, `max_c`, `trip_c`, `release_c`, `trips`, `mv`, `held`), `wired` (the [wired lights'](wired-lights.md) fades since boot: `fade_ticks`, `fade_late` - over 20 ms after the step before - and `fade_max_gap_ms`), `wled` (with `CONFIG_ZBC_WLED`, on by default: the [WLED interface](wled.md): `enabled`, `room`, `pixels`, `listening`, `live`, `override`, `others_off`, `lights_off` (the room's other lights the running stream holds off), `fps_in`, `source`, `protocol`, `packets`, `refused`, `sessions`, `taken`, `dropped_by_hand`, `frames`, `frames_failed`, `late`, `last_end`), `zigbee.ent` (with `CONFIG_ZBC_WLED`: the entertainment frames behind it: `active`, `streams`, `frames_sent`, `frames_refused`, `sync_sent`/`sync_delivered`/`sync_undelivered`, `balance`, `rejected`, `answers_heard`, `relay_heard`), and with `CONFIG_ZBC_HEAP_WATCH` the deepest drop per route (`heap.routes`), the boot-wide lows with what was happening (`heap.lows_between_requests`, a low inside a request named by `route`) and the events to match them (`heap.marks`; with `CONFIG_ZBC_HEAP_WATCH_TASKS` also `heap.tasks`) - only here, never in `/api/state` |
| `GET` | `/api/state` | `status`, `devices`, `groups`, `buttons`, `remotes` and `auth` in one request; `?rev=` answers `unchanged` without the tables when nothing moved. While a Matter device is being paired that may need Bluetooth, the answer is only `{"busy":"pairing"}`, because the memory for more is not there. While a Thread device downloads firmware that the coordinator fetches from a URL, it is only `{"busy":"update","name","node_id","to_version","to_version_string","offset","size"}`, unless Zigbee pairing is open |
| `GET` | `/api/settings` | global settings: `backup` (whether this build has the two routes below), the fade time, `wifi_sleep`, `warm_off`, `antenna` (the board's [antenna switch](radio.md#antenna-switch): `none`, `xiao` or `xiao_external`), `wled` (`enabled`, `room`, `others_off`; absent from a build without `CONFIG_ZBC_WLED`), `zigbee_channel` (the channel the network is on), the coordinator's own name, Adaptive Lighting's `location`, `time_zone` (`posix`, `name`, `offset_s` now; `null` until one is set), `sun` (today's `rise`, `noon`, `set`, `polar`; each room's day is `/api/groups/{id}/day`), and `thermal` (the overheat sensor, with the pins it can use in `adc_pins`) |
| `POST` | `/api/settings` | `{"transition_ms":400}` (0-10000), `{"wifi_sleep":true}` (takes effect at once), `{"warm_off":true}`, `{"antenna":"xiao"}` (takes effect at once; `409` while a light, a button or the overheat sensor uses GPIO 3 or 14), `{"name":"Living Room Hub"}`, `{"location":{"lat":48.14,"lon":11.58}}` (`null` forgets it) and/or `{"time_zone":{"posix":"CET-1CEST,M3.5.0,M10.5.0/3","name":"Europe/Berlin"}}` (the zone the rooms' sunrise and sunset limits are read in; `null` forgets it, refused with `409` while a room has limits) and/or `{"thermal":{"gpio":3,"b":3350,"r0_ohm":10000,"rs_ohm":10000,"ntc_to":"gnd","trip_c":75}}` (any subset; `"gpio":null` switches it off; takes effect at once) and/or `{"zigbee_channel":15}` (11-26: moves the network, keeping its pairings; `zigbee.channel_move` in `/api/status` follows it; `409` while the network is not up or a move or survey runs) and/or `{"wled":{"enabled":true,"room":1,"others_off":true}}` (any of the keys; `"room":null` for none; `others_off` switches the room's other lights off while a stream runs, read when one starts; `400` in a build without `CONFIG_ZBC_WLED`); every key is optional, and `"name":""` restores the default |
| `GET` | `/api/wifi/scan` | networks in range, with `channel` and `second` (`"above"`/`"below"` for a 40 MHz network) |
| `POST` | `/api/zigbee/scan` | starts a channel survey (`202`; `409` while the network is not up or a move or survey runs) |
| `GET` | `/api/zigbee/scan` | the survey: `state` (`idle`/`running`/`done`/`failed`), `channels` (each energy scan's reading in dBm, per channel 11-26) and the other Zigbee `networks` heard |
| `POST` | `/api/wifi` | `{"ssid":"…","password":"…"}`, then reboots |
| `POST` | `/api/wifi/test` | from the setup hotspot only: `{"ssid":"…","password":"…"}` tries the network first, stores it and restarts onto it once it has an address; `GET` says how it went, in `state`: `checking`, `joined`, `wrong_password`, `security` (it wants a password, or offers nothing newer than WPA), `not_found`, `no_address`, `not_saved` or `failed` |
| `POST` | `/api/wifi/resume` | leaves a setup hotspot started by ten button presses, back onto the stored network; `/api/status` shows `temporary_hotspot`, `home_ssid` and `returns_in_s` while one runs |
| `POST` | `/api/restart` | restarts the coordinator, erasing nothing; `409` while a new image is on trial and Wi-Fi has not come up (the restart would roll it back). Built with `CONFIG_ZBC_CRASH_TEST`, `{"crash": "abort"}`, `{"crash": "fault"}` or `{"crash": "stack"}` crashes it instead, to test `last_crash` |
| `DELETE` | `/api/wifi` | on a [Light Node](light-node.md) only: forgets the stored network and restarts. `200` |
| `POST` | `/api/factory_reset` | forgets the Zigbee network, devices, Wi-Fi, Matter controllers, Matter lamps and remotes, and access keys (no body, or `{"scope":"all"}`); `{"scope":"zigbee"}` keeps Wi-Fi, Matter and the keys. Neither makes a new Thread network: its name, PAN ID and key stay. `400` for any other scope, `409` while the Zigbee network is not running, as in the setup hotspot, because leaving it needs the stack - nothing is erased in either case |
| `GET` | `/api/backup` | (with `CONFIG_ZBC_CONFIG_BACKUP`, on by default; `/api/settings` says `"backup"`) the configuration as a file (JSON Lines, `application/x-ndjson`): settings, devices and their names, rooms, curves, buttons, wired lights, Matter lamps and remotes, Adaptive Lighting, the Wi-Fi network with its password in plain text, and the access keys as their hashes. Not the Zigbee network, its channel, the Thread network, or the Matter controllers. `?omit=wifi,auth` leaves either secret out, and the file's header says so (`omitted`); any other name answers `400`. Over the setup hotspot always `403` |
| `POST` | `/api/restore` | (with `CONFIG_ZBC_CONFIG_BACKUP`) a file from `GET /api/backup` as the raw body, up to 64 KB. Checked whole and staged; then the coordinator restarts and the boot replaces the configuration with the file's - a setting or table the file does not have is removed. `?keep=wifi,auth` keeps this coordinator's Wi-Fi or keys, and so does a file that left them out; a file with no Wi-Fi never removes it. Over the setup hotspot a coordinator that has keys wants one (`401`). Answers `{"ok":true,"addresses_kept":…,"entries":…,"skipped":…,"wifi":…,"auth":…}`: `addresses_kept` false means the file is from another Zigbee network, and its devices are offline until paired again here. `400` with the reason for a file it will not restore (cut short, damaged, a table from a newer firmware), `409` while the Zigbee network is not up, `413` above 64 KB, `507` without room in flash to stage it - nothing changes in any of those |

## WLED

Only while the [WLED interface](wled.md) is on; `404` otherwise, and in a build without `CONFIG_ZBC_WLED`. No key: WLED clients send none.

| Method | Path | Purpose |
|---|---|---|
| `GET` | `/json`, `/json/si` | `state` and `info` together (`/json` adds `effects` and `palettes`) |
| `GET` | `/json/info` | WLED's info: `ver`, `vid`, `leds.count` (the pixels), `udpport` (21324), `live`, `name`, `wifi`, `mac`, `ip` |
| `GET` | `/json/state` | `on` (the room is lit), `bri`, `live`, one segment of all the pixels |
| `GET` | `/json/cfg`, `/json/eff`, `/json/pal`, `/json/fxdata`, `/json/nodes` | what clients read before they stream |
| `GET` | `/ws` | Only with `CONFIG_ZBC_WLED_WS`: WLED's WebSocket, which the WLED apps need to show the device online. It sends `{"state", "info"}` when it opens, takes the same commands as `POST /json/state`, and answers each with the new state. |
| `POST`/`PUT` | `/json/state` | `{"live":false}` ends a stream (the room goes back, or off with `"on":false`); `{"on":true\|false\|"t"}` switches the room while nothing streams; `{"bri":128}` scales the stream; `{"v":true}` answers with the state |

Pixels arrive by DDP on UDP 4048, or by WLED's own UDP protocols on UDP 21324 (WARLS, DRGB, DRGBW,
DNRGB; byte 1 the timeout in seconds, 255 for none).

## Matter

| Method | Path | Purpose |
|---|---|---|
| `GET` | `/api/matter` | pairing code, QR payload, `thread` (same object as in `/api/status` when `CONFIG_ZBC_THREAD` is enabled), which controllers it is in (`ours` marks the coordinator's own fabric) and each one's `subscriptions` (`live`, `kept` to resume after a restart, the controller's intervals, `resume_tries`, `live_after_s`), whether pairing is open, the last commands controllers sent, and `controller`: its own `fabric_index`, each paired Matter device with its subscription (`online`, `drops`, `reports`, `last_error`, `lamps`, `remotes`, `is_icd`, `thread`), and the `pairing` in progress (`state`, `step`, `error`, `lamps`, `remotes`, `heap_low` per step). `group_list` has what the bridge last saw and wrote for each room. `device_list` has each device endpoint shown on its own: `ieee`, `ep`, `kind` (`light`, `occupancy`, `remote`, or `switch` for one of a remote's buttons, with its `key` and the `remote` endpoint it is inside), the `button` record behind a switch or sensor, its Matter `endpoint`, `reachable`, `writes` and `last_err`; `devices_skipped` counts the ones asked for that have no endpoint, and `devices_low_memory` says some of them wait for the heap to have room |
| `POST` | `/api/matter/window` | opens pairing for 15 minutes |
| `POST` | `/api/matter/reset` | asks every Matter device to forget the coordinator, forgets every Matter controller, Matter lamps, Matter remotes and its own fabric, then reboots |
| `GET` | `/api/matter/pair` | the last Matter pairing or the one running, as in `/api/matter` `controller.pairing`: `state` (`idle`, `running`, `done`, `failed`), `step`, `error`, `node_id`, `lamps`, `remotes`, `retries` (1 once the handshake failed and was started again), `s_ago`, `heap_low` (the lowest free memory since the restart, per step) and, when none runs, `log`: the last error lines of the pairing, where a wrong code, a lack of memory and a device that refuses can be told apart. Ask this one, every few seconds, while a pairing runs: memory is short then, and the whole of `/api/matter` takes several KB to answer |
| `POST` | `/api/matter/pair`, `/api/matter/lamps/pair` | `{"code":"3497-011-2332"}` or `{"code":"MT:…"}` pairs a Matter light or remote (on-network mDNS or factory-new BLE + local Thread), `202`; progress in `GET /api/matter/pair`. `409` while one runs, while a Zigbee or Thread device is getting firmware, or when the coordinator has no fabric slot left |
| `POST` | `/api/matter/nodes/{node}/rescan` | reads a paired Matter device's lights and switch endpoints again, `202` |

## Firmware

See [Firmware updates](updates.md), [Updating Zigbee devices](zigbee-device-updates.md) and [Updating Thread devices](thread-device-updates.md).

| Method | Path | Purpose |
|---|---|---|
| `POST` | `/api/update/prepare` | (this route and the three below want a key over the setup hotspot too, once there is one) restarts into the updater, `202`; poll `/api/status` until it says `"updater": true`, then upload |
| `POST` | `/update` | multipart firmware upload, ESPHome's shape; the coordinator answers `503` and restarts into the updater, which takes the retried upload. A refused file gets `400` and the reason in `X-Ota-Error`: not an app image, one for another chip, or one from an older ESP-IDF than the bootloader's ([updates](updates.md#going-back-to-an-older-version)) |
| `POST` | `/api/updater/image` | multipart `elixcon_light_hub_updater.bin`: replaces and checks the updater while the coordinator runs; `/api/status` `ota.updater_valid` says whether it is whole. `400` without writing anything for an updater from an older ESP-IDF than the bootloader's |
| `POST` | `/api/updater/run` | restarts through the updater and straight back, `202`; how a coordinator on an older partition table gets the new one (`ota.layout` is `"old"`, and `ota.layout_reclaim_kb` is what that gives to the coordinator's firmware) |
| `GET` | `/api/zigbee/ota` | the active Zigbee device firmware stream, buffer status (`ring`, `buffered`, `source`), target, transfer and last query: the same object as `zigbee.ota` in `/api/status` |
| `POST` | `/api/zigbee/ota/url` | `{"url":"https://…","ieee":"0x…"\|null,"manufacturer_code"?:N,"image_type"?:N,"file_version"?:N,"file_size"?:N}` streams firmware directly via HTTP/HTTPS `Range` requests through a buffer in RAM of at most 16 KiB and auto-notifies `ieee` once probed (`202`); the optional numbers are the index entry's, checked against the header of the image in the file (`file_size` is the image's size there, not the download's); `409` while another fetch or download runs, or a Matter device is being paired; `500` without the memory for it |
| `POST` | `/api/zigbee/ota/stream` | `{"header_b64":"…","ieee":"0x…"\|null}` starts a browser-pushed local-file stream from a base64-encoded 56–69 byte unwrapped OTA header; polls return `need_offset`/`need_len` for the next window; refused as `/url` is |
| `POST` | `/api/zigbee/ota/chunk?offset=N` | raw `application/octet-stream` bytes, at most 16 KiB, starting at 1 KiB-aligned `offset` for an active `/stream` session; returns updated `zigbee.ota` status |
| `DELETE` | `/api/zigbee/ota/image` | cancels any active URL fetch or push stream, aborts an active transfer, and forgets the image |
| `POST` | `/api/zigbee/ota/notify` | `{"ieee":"0x…"}` gives the image to that device and asks it to fetch it; `{}` asks every listening device to report its firmware, giving nothing |
| `POST` | `/api/zigbee/ota/target` | `{"ieee":"0x…"\|null}` names or clears the device, without asking it |
| `POST` | `/api/zigbee/ota/ask` | `{"ieee":"0x…"}` makes the device report the firmware it runs (`ota` in `/api/devices`); offers nothing and needs no image. A sleepy remote answers once woken (for ten minutes) |
| `GET` | `/api/thread/ota` | (with `CONFIG_ZBC_THREAD`) the active Thread device firmware stream, buffer status, target, BDX transfer, last CSA DCL check and last query: the same object as `thread.ota` in `/api/status` |
| `POST` | `/api/thread/ota/ask` | `{"node_id":"…"}` reads Endpoint 0 software/hardware versions and OTA Requestor state from a local Thread node (`202`; arms a 10-minute wake-read for sleepy ICD remotes) |
| `POST` | `/api/thread/ota/check` | `{"node_id":"…"}` queries CSA MainNet DCL on demand for a newer firmware matching that local Thread node (`202`; result appears in `thread.ota.check`) |
| `POST` | `/api/thread/ota/url` | `{"node_id":"…","url":"https://…","vendor_id"?:N,"product_id"?:N,"software_version"?:N,"file_size"?:N}` streams a Matter `.ota` image over HTTPS (`Range` requests or sequential `200 OK` over TLS 1.3) through the shared RAM ring and announces it to `node_id` once verified (`202`); refuses non-Thread nodes (`400`) and concurrent OTA or BLE pairing (`409`) |
| `POST` | `/api/thread/ota/stream` | `{"node_id":"…","header_b64":"…"}` starts a browser-pushed local `.ota` stream from its base64-encoded Matter OTA header (`16 + HeaderSize` bytes, <= 1040 B) |
| `POST` | `/api/thread/ota/chunk?offset=N` | raw `application/octet-stream` bytes starting at 1 KiB-aligned `offset` for an active `/api/thread/ota/stream` session; returns updated `thread.ota` status |
| `POST` | `/api/thread/ota/notify` | `{"node_id":"…"}` sets the single target to that local Thread node and sends `DefaultOTAProviders` + `AnnounceOTAProvider` (`202`; retries on wake for sleepy ICD remotes) |
| `POST` | `/api/thread/ota/target` | `{"node_id":"…"\|null}` names or clears the admitted Thread target node without announcing (`200`) |
| `DELETE` | `/api/thread/ota/image` | cancels any active Thread URL fetch or push stream, aborts an active BDX transfer, and clears the target |
