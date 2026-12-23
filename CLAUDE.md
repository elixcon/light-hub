# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

ESP32-C6 firmware (ESP-IDF v6.0.3, C with some C++ for Matter) that runs a Zigbee coordinator and
an OpenThread FTD Leader in parallel on the single 802.15.4 radio (via a native Multi-PAN radio
multiplexer in `components/ieee802154`), joins Wi-Fi on the same chip, bridges each room to Matter,
controls Matter-over-Wi-Fi and Matter-over-Thread lights and remotes (with on-demand BLE
commissioning), and serves a Svelte web UI. Target: 4 MB flash, built with `-Os`. User-facing docs
are in `docs/`; `docs/development.md` has the source layout, the crash-decoding procedure and the
shared-radio settings.

`node/` is a second firmware, the Light Node: a Zigbee end device for wired lights and buttons, with
Wi-Fi only for configuration. See the section of that name below.

Source comments and `web/README.md` point at sections of this file by name ("State is never
assumed", "Commands go through a per-endpoint gate", "Move/Stop", the remote section). Keep those
headings when editing.

## Commands

```sh
. ~/esp/esp-idf-v6/export.sh       # every new shell; needs zopfli on PATH too
idf.py build                       # builds the coordinator AND the updater (subproject)
idf.py -p /dev/cu.usbmodem* flash monitor   # bootloader, full partition table, both apps
idf.py app-flash                   # coordinator only
idf.py updater-flash               # updater only
idf.py -C updater build            # the updater on its own
idf.py -C node build               # the Light Node and the same updater
idf.py menuconfig                  # options under "Elixcon Light Hub" (main/Kconfig.projbuild)
```

Never run `idf.py erase-flash` unless the user explicitly wants to lose the Zigbee network, paired
devices, keys and Wi-Fi credentials.

Host tests (plain `cc`, no ESP-IDF, about a second):

```sh
make -C test                       # build and run all
make -C test test_gate && test/test_gate   # one test
make -C test clean
```

Web UI (`web/`, Node):

```sh
npm install
npm run build        # writes both pages, ../main/www and ../node/main/www, each under the 150 KB gzipped gate
npm run dev          # HMR, proxies /api and /update to http://zigbee.local (ZBC_TARGET=http://host:port)
npm run dev:mock     # HMR against mock/server.mjs, no hardware needed
npm run check        # svelte-check
npm test             # all; one file: node --test test/curves.test.ts
```

CI (`.github/workflows/firmware.yml`) builds from `sdkconfig.defaults`. `sdkconfig` is local and
gitignored, so put new defaults in `sdkconfig.defaults`. CI also fails if the committed
`main/www/index.html` or `node/main/www/index.html` differs from what `web/` builds.

Release files (factory image, USB zip, app and updater images, ELF): `tools/make-release.sh build
dist` after `idf.py build`, and `tools/make-release.sh node/build dist` for the node. A `v*` tag makes
CI publish them as a GitHub release. The firmware version is `git describe`, so tag first.

## Architecture

### Two images, one app partition

`partitions.csv` has a 704 KiB (`0xB0000`) `updater` (factory) and one 3.19 MiB (`0x330000`) `app`
(ota_0) instead of two OTA slots. An update restarts into the updater (`updater/`), which writes `app`
and restarts into it, and an image that never confirms rolls back to the updater. `cmake/zbc_updater.cmake`
builds `updater/` as an ExternalProject. `components/partition_layout` makes the coordinator build
against a derived table without the updater row, `build/partitions-app.csv`, generated at every
configure and never committed. `cmake/zbc_updater.cmake`, shared with the node, then swaps the full
table back into the flash targets. The data partitions' offsets and the updater's `0x20000` start
must never move: a USB flash of a new table has to keep every stored setting, and Shelly Gen4
in-place conversion expects `updater` at `0x20000`.
`updater/main/convert.c` rewrites other firmwares' tables (Shelly, ESPHome) and this project's older
ones (relocating a valid `app` downward in-place when `app` moves earlier).

The updater compiles shared modules (`wifi_manager.c`, `settings.c`, `auth.c`, `ota.c`, ...) from
`../../main` by path. Never copy them, and keep them free of Zigbee and Matter dependencies.
`updater/main/stubs.c` stubs what it lacks, and `updater/main/{httpd_mini.c,mdns_mini.c}` provide
small drop-in subsets of `esp_http_server` and `espressif/mdns` so the updater fits in 704 KiB.

### Layers

- `http_server.c` is transport: REST under `/api` (see `docs/api.md`) plus the embedded page. A route is
  registered with `guarded`, or with `guarded_key` where what it does outlasts the setup hotspot (keys,
  a restore, firmware). One
  request at a time (`esp_http_server`), so the UI polls one route, `GET /api/state?rev=`, which
  answers `unchanged` when `state_rev` has not moved. Anything the page shows must call
  `zbc_state_bump()` when it changes, or it shows stale.
- `lighting.c` is policy. It turns "room to N %" into per-lamp commands through response curves
  (`curve_db.c`, monotone cubic `zbc_pchip`), fades, Warm while off, and Adaptive Lighting
  (`sun.c`, `tz.c`). It dispatches to Zigbee (`zb_coordinator.c`), wired lights (`local_lights.c`,
  LEDC and MCPWM PWM, with `ntc.c`/`thermal.c` overheat hold) or Matter lamps (`matter_ctl.cpp`).
  `zb_coordinator` knows nothing of groups or curves.
- `zb_coordinator.c` handles the stack task, network formation, device interrogation (capabilities
  from clusters and ColorCapabilities, never a model list), reporting, the command gate, settle
  reads, remote frames, the raw ZCL Zigbee OTA server and the worker task. Because
  `esp-zigbee-lib`'s built-in OTA server cannot answer `WAIT_FOR_DATA` (`0x97`) and calls file
  reads synchronously in `zb_main_task`, `zcl_raw_frame_handler` intercepts client-to-server cluster
  `0x0019` requests (returning `true` before duplicate rejection) and answers them asynchronously
  from `zb_work_task` via `ezb_apsde_data_request`, backed by the shared RAM ring buffer in
  `ota_stream.c` (shared by `zb_ota.c` and `thread_ota.cpp`), fed by on-demand HTTP/HTTPS `Range`
  fetches, sequential `200 OK` TLS 1.3 streams (with a 4 KiB look-ahead window when a CDN ignores
  `Range`, `CONFIG_MBEDTLS_TLS_CLIENT_ONLY=y`, `CONFIG_MBEDTLS_SSL_PROTO_TLS1_3=y`,
  `CONFIG_MBEDTLS_DYNAMIC_BUFFER=n`), or browser chunks. The ring is on the heap only while a
  device reads it, and never during a Matter pairing: each needs most of the free heap, so
  `ota_stream_hold` refuses a pairing while Zigbee or Thread firmware is sent, and holds streams
  off while one runs.
- `*_db.c` are NVS-backed registries: devices keyed by IEEE address, groups of (device, endpoint),
  curves, buttons, wired lights, Matter lamps (`mlight_db.c`), Matter remotes (`mremote_db.c`,
  synthetic IEEE `02:5A:42:43:52:00:<id>`), Adaptive Lighting, and which device endpoints Matter
  shows on their own (`mexp_db.c`), and the level each dark lamp comes back at (`level_db.c`,
  written by `lighting.c` after an off). `device_db.c` stores a record per device, written field by
  field, so a change rewrites that device alone; a whole table under the old key `devices` (from an
  older build, or a restore) replaces the records at boot (host-tested by `test_devrow`).
  `button_db.c` keeps every button's rules in one pool behind
  the buttons, laid out as stored, so a save writes the table in place (host-tested by
  `test_bdbpool`). `config_backup.c` saves and
  restores them, and the restore is applied at boot before any table loads.
- `buttons.c` runs every button's rules: pins, remote keys (Zigbee via `remote.c` and Matter
  Generic Switch via `matter_switch.c` -> `zb_inject_remote_event()`), and motion sensors, which
  are buttons with a third source (`ZBC_BTN_SRC_SENSOR`, events motion and clear in the first two
  gesture slots). It also runs rules' delayed actions from its own task. The occupancy machine
  (`motion_step`) and the delay table are host-tested (`test_motion`, `test_delayed`).
- `components/ieee802154/` overrides ESP-IDF's `ieee802154` driver when `CONFIG_IEEE802154_RADIO_MUX`
  is enabled (off on `node/`). OpenThread is compiled with `-include esp_ieee802154_ot_remap.h` on
  `esp_openthread_radio.c` (`ESP_IEEE802154_MULTIPAN_0`), leaving the global `esp_ieee802154_*`
  symbols for prebuilt `esp-zigbee-lib` (`ESP_IEEE802154_MULTIPAN_1`). The mux arbitrates TX,
  isolates TX security registers, routes RX by `mpf_index`/PAN ID (fanning out broadcast `0xFFFF`),
  and locks both stacks to Zigbee's channel (with safe survey and Pending Dataset migration hooks).
  `thread_mgr.c` runs the OpenThread FTD Leader, local SRP + DNS-SD Server, and on-mesh ULA prefix.
- Matter is C++. `matter_bridge.cpp` exposes one dimmable light per group and, where `mexp_db` asks,
  a device endpoint on its own: a lamp through the `lighting_target_*` calls a room uses, a remote
  as a bridged node with a child Generic Switch endpoint per button (`buttons.c` posts every gesture
  to it), a motion sensor as an Occupancy Sensor that follows `buttons_sensor_state`.
  `matter_fabric.cpp`/`matter_commission.cpp`/`matter_ctl.cpp`/`matter_ble.cpp`/`matter_srp.cpp`/
  `thread_ota.cpp` are the controller and local-Thread OTA provider (cluster `0x0029` on Endpoint 0 +
  async BDX sender + CSA DCL client) for Wi-Fi and local Thread Matter lights and remotes
  (`matter_priv.h` is internal and runs on the CHIP thread; `matter_ctl.h` is the C API). NimBLE is
  quiesced right after `esp_matter::start()` and brought up only on demand during BLE commissioning,
  then torn down before local Thread SRP resolution and CASE.
- Leaf modules have no ESP-IDF dependencies and compile whole in host tests: `remote.c`,
  `matter_switch.c`, `matter_ota_file.c`, `name_copy.h`, `colorspace.c`, `gradient.c`, `led_mix.c`, `sun.c`, `tz.c`, `ntc.c`,
  `zb_ota_file.c`, `light_math.h`, `frame_dup.h`, `btn_gesture.h`, `node_proto.h`, and in `node/main`
  `node_mode.c`, `node_fallback.c`, `node_zcl.c`. Keep them that way.
- `main/CMakeLists.txt` links several `-Wl,--wrap=` hooks: the 802.15.4 driver (`radio_ed.c`
  restarts energy scans the driver abandons, `radio_coex.c` counts frames and adjusts send
  priority), `ChipDnssdResolve` (`matter_srp.cpp` resolves local Thread `_matter._tcp` nodes from
  OpenThread's SRP Server before falling back to Wi-Fi mDNS), `ble_gap_disc` and `peer_init`
  (`matter_ble.cpp`: CHIP's BLE scan ended unnoticed after 60 s and left Wi-Fi no airtime, and its
  GATT tables kept 6 KB after a pairing), `esp_panic_handler` (`crash_log.c`),
  the heap per-task hooks (`heap_watch.c`), and lwIP's ICMP errors (`icmp_limit.c` sends at most
  ten a second, so a flood of datagrams to a closed port cannot fill the Wi-Fi transmit queue with
  replies).
- `main.c` fixes the startup order: NVS, crash log, config restore, registries, Wi-Fi, HTTP, Zigbee,
  Matter.

### The Light Node

`node/` is a project of its own, because `CONFIG_ZB_ZED` selects another Zigbee library at compile
time. It builds against the same `partitions.csv` with the same updater, and compiles what it shares
from `main/` by path, so keep those files free of rules, rooms and Matter: `local_lights.c`,
`led_strip_out.c`, `gradient.c`, `colorspace.c`, `led_mix.c`, `light_db.c`, `button_db.c`, `btn_gesture.c`, `http_util.c`, `http_wired.c`, `ota.c`, `wifi_manager.c`.
`node_state_rev.c` replaces `state_rev.c`, so a change wakes the attribute sync.

- To the hub it is an ordinary lamp per light, with its receiver on. A light's endpoint is its
  `light_db` id. Endpoint 200 carries private cluster `0xFC80` (`main/node_proto.h`), which is how the
  hub recognises a node: from its clusters, as with any device.
- `raw_frame` in `node_zb.c` takes lamp commands from the stack so `local_lights.c` does the fade, and
  the attributes follow `local_light_get`, per "State is never assumed".
- Modes are chosen at boot (`node_mode.c`) and changed by restarting. Only `NODE_MODE_ZIGBEE` is normal,
  and it starts no Wi-Fi or HTTP. A paired node's hotspot keeps Zigbee off.
- A hub's warm off treats a node's light as wired (`off_endpoint`): no dim first, because the level it
  comes back to lives on the node, and a dim would overwrite it.
- A button's gesture goes to the hub as a key of the control endpoint, and the rules are the hub's. A
  local fallback light runs only once the stack has given up on a press; see `node_fallback.h` for how
  a double toggle is avoided.
- Every planned restart brings the lights back as they were: `local_lights_before_restart` runs as a
  shutdown handler, which on the node stores every light and the ask to resume, and on a hub only what
  is waiting to be stored. So shared code may call `esp_restart()`; one that joins a network calls
  `wifi_manager_before_joining()` first, or a paired node boots into Zigbee alone.
- The node's tasks call the stack between `stack_enter` and `stack_leave`, since the stack can stop under
  them. Losing the parent is only signalled, and commissioning does nothing while the stack calls itself
  joined: `EZB_ZDO_SIGNAL_PARENT_LOST` starts a scan, and a leave with rejoin once the network answers.
  That leave erases the stored network until the rejoin has worked, so never leave without an answer.
- A button's id is its key plus one, so ids stay within `NODE_MAX_KEYS` (`button_db_wired_only`).
- Any restart of an image on trial is a rollback. Clear the stack's data with `node_zb_forget_network`
  (NVS namespace `zigbee`), not `esp_zigbee_factory_reset`, which restarts.

### Threading rules

- The Zigbee stack lock (`esp_zigbee_lock_acquire`) guards every SDK call. Public `zb_*` functions
  take it themselves and may be called from any task. Zigbee callbacks already hold it, so they
  must not take it, block or send.
- Nothing that takes the stack lock may run on the esp_timer task. All esp_timer callbacks share
  one task with the 10 ms button sampler, whose debounce and gesture timing depend on that rate.
  Timers only notify a task (`work_post` in `zb_coordinator.c`, `al_task` in `lighting.c`).
  Timer callbacks use spinlocks, never mutexes.
- The Matter controller code runs on the CHIP thread or under the CHIP stack lock.

## Design rules

### State is never assumed

Every command answers `202`. The lamp's report or read-back decides the state, never the fact that a
command was sent. After a command, settle reads (keyed per short address and endpoint, re-armed from
the transition time) check where the lamp ended up and correct it a bounded number of times
(`corrections` in `/api/status`): on/off, a level more than `ZBC_LEVEL_TOLERANCE` from the one
sent, and a colour temperature or hue/saturation outside its tolerance (xy is not read back). A
command the stack could not deliver, level or colour, is re-sent twice at once,
then up to three times later (`ZBC_LATER_TRIES`: after 5 s, then a probe interval apart), unless a
newer command or the device's announce ends that. A device that stops answering is marked gone, gets
`503`, and a command to it is treated as a probe. A probe keeps the later tries only while the
device has been gone for less than `ZBC_UNREACH_OUTAGE_US`; after that it is one frame. The UI
mirrors this in `web/src/lib/state.svelte.ts`: an optimistic `pending` value clears on exact
agreement or after `PENDING_TTL_MS`.

A room's on or off is the one belief: `lighting_group_lit`, for buttons, Matter and the page alike,
takes what a lamp was told in the last 6 s before its report, and an unreachable lamp for not known
(`zbc_believed_on`). It changes with time alone, so `lighting_rooms_lit` is part of `rev`.

### A neighbour that acknowledges is there

The stack takes a router for a neighbour only while its Link Status broadcasts arrive, and Wi-Fi hides
many. After four missed in a row it sends that lamp nothing until one gets through (56 s with every
broadcast lost), and once, after an update, it sent nothing until the first had. `near_work` in
`zb_coordinator.c` looks at the neighbour table every five seconds: one that has acknowledged a frame
of ours at the MAC within 15 s (`radio_coex_acked_ago_us`) has its age set back, any other is asked
something small first (`test_near`). A neighbour without an outgoing cost is given one only in the
first minute after a start: later it means that the lamp does not hear the hub, and the stack must
route round. `neighbour_set_locked` uses `ezb_nwk_set_neighbor_info`, a certification utility of the
library, which also fixes the link quality of every later frame from that device in the MAC filter;
`mac_filter_remove_lqa`, in none of the library's headers, undoes that. Recheck both on an upgrade.

### Commands go through a per-endpoint gate

Every state-changing Zigbee command is a `zbc_cmd_t` that passes through a gate with two channels
per endpoint (level/on-off and colour), one frame in flight each, released by the APS delivery
confirmation. An undelivered command is re-sent from its slot. The UI likewise keeps one command on
the wire at a time (`sendCommand`) and throttles sliders per path. The gate and settle scheduler
are host-tested (`test_gate`, `test_settle`), because their failure on hardware shows up only as a
temperamental lamp.

### Rooms are fanned out, not group-cast

A group is a coordinator-side member list. Commands go to each member's own route rather than as a
ZCL group-cast, so a lamp that is reset and rejoins needs nothing re-applied.

### Move/Stop

Never send an edge-triggered Move/Stop to a lamp: if the Stop is lost the lamp runs to a rail, and
some lamps ignore Stop. Holds (`buttons.c` `run_hold`) and Matter Move (`matter_bridge.cpp`) send
repeated steps. Each one aims one interval ahead of the sweep, with a transition of exactly that
interval, so the lamp keeps moving and a lost frame is repaired by the next one.

### Remotes

Everything model-specific about a Zigbee remote lives in `remote.c` (decoding by model via
`remote_model()`), Matter Generic Switch decoding lives in `matter_switch.c` (where each switch
endpoint arrives as key `0` on its own Matter endpoint; a wheel's other channels arrive as its first
when `all_channels` is set, `mremote_button_ep`), and `web/src/lib/remotes.ts` mirrors both
layouts. Each entry must follow the frames/events the device actually sends or its specification /
zigbee2mqtt converter.

### Gradients and effects

A gradient is one to five CIE xy colours along a strip (`gradient.h`); one is a plain colour. Three
lights take one, and `lighting_set_gradient` routes to each:

- A Hue gradient lamp, by command 0 of Philips' cluster `0xFC03` (manufacturer `0x100B`). It is a
  `ZBC_CMD_GRADIENT` in the gate's colour channel; the colours do not fit a `zbc_cmd_t` and live in
  `s_grad`, which the command names by `gen`. `ZBC_FEAT_GRADIENT` is the cluster beside Color
  Control, which ordinary Hue bulbs list too, so the lamp's state attribute (`0x0002`) is read back
  after delivery and decides: shown, sent again (twice at most), or not taken. The answer is taken
  in at APS (`grad_note_aps`), since the cluster is on no endpoint of ours.
- A wired LED strip (`ZBC_LIGHT_STRIP`): `local_lights.c` renders pixels (region `strip`) and
  `led_strip_out.c` sends them by RMT (region `ws-encode`). Two strips, the chip's two TX channels.
- A Light Node's strip, which lists `0xFC03` and takes the same command, so the hub has no code for
  it. The node answers the state read with a frame of its own (`node_zcl_state_rsp`).

An effect (`zbc_effect_t`, numbered for good: a button rule stores the number) runs by itself over
the light's colours and level. Philips' codes ride in the same command 0, an effect byte and a speed
(0 slowest); Aurora is ours (`0x80`) and goes only to our strips. `lighting_set_effect` routes as a
gradient does: a wired strip runs it in `local_lights.c` (region `effects`: integer frames every
20 ms, randomness a stateless hash of pixel and time), a node's strip or a Hue lamp gets
`zb_set_effect`. `ZBC_FEAT_EFFECTS` is a light endpoint listing `0xFC03`; a node offers
`ZBC_EFFECTS_STRIP`, any other lamp `ZBC_EFFECTS_HUE`, and the lamp's report decides. The read-back
slot (`zbc_grad_t`, region `grad-check`) has a gradient part and an effect part with a state each,
since a lamp may take one and refuse the other. One frame carries whatever is pending, because the
gate's colour channel keeps only the latest command; a colour command that pushes out a queued
effect frame has it sent again (`send_due_us`). Matter has no effects.

An RGBW strip mixes through `led_mix.c`: the four LEDs' XYZ (datasheet typicals, the white LED on
the Planckian locus at its kelvin), each colour solved for and then given as much white as it
allows, never `min(r, g, b)`. Three gains per strip (`strip_gain`, set by eye against
`local_light_compare`) scale the red, green and blue columns. The floats run only when a colour
changes, at 61 anchors (`STRIP_STEPS` 60, the lcm of 1-5, so every stop of every layout falls on
one); frames are integer. Layouts are line, loop and mirrored (`ZBC_STRIP_F_LOOP`/`_MIRROR`), with
the first colour at `strip_turn`, in 256ths of the ring. `strip_rainbow` is the percentage of the
wheel the rainbow shows at once (0 is all); below 100 a loop is drawn mirrored, or it would have a
seam. A strip's range is `cold_k`/`warm_k` and its white LED's kelvin `neutral_k`. `zbc_light_t` has
no bytes left, padding included: the next field needs `LIGHT_BLOB_VERSION` bumped, which today
discards the table. The hub re-reads a node's colour capabilities and range at every announce
(`simple_desc_result`, nodes only), and the node's endpoint digest covers the range, so a change on
the node reaches the hub at its next start.

While a light shows a gradient, colour sent by policy (curves, Adaptive Lighting, Warm while off) is
refused quietly (`gradient_holds`, `LIGHTING_ERR_GRADIENT`); a colour set by hand ends it. During an
effect policy colour goes through and becomes the effect's colour. Strips, gradients and effects
have run on a Light Node with a ring of 16 SK6812 RGBW LEDs, from its own API. A hub
sending them to a node or a Hue lamp has not, nor a strip wired to a hub: `test_gradient`,
`test_huegrad` and `test_nodezcl` stand in for those. The Philips format is from Bifrost and
zigbee2mqtt.

### Wired-light PWM

`zbc_pwm_place_n` spreads a light's channel pulses evenly over the period. A pulse that would wrap
past the period's end is emitted as its complement with the GPIO output inverted, so LEDC is never
given `hpoint + duty > max`.

Channels 6-11 are MCPWM (numbering in `light_math.h`). An operator has two comparators for its two
outputs, so a pulse cannot sit anywhere: timers count up and down, and each output is centred on its
timer's zero or peak (`zbc_mcpwm_out`, `slot.peak`). One timer per operator; units at one frequency
are synced to the first at the phase the plan gives (`zbc_mcpwm_unit_deg`). `zbc_pwm_plan` gives
LEDC the lights while any split lets it, so a set LEDC alone can run is planned exactly as before.
An MCPWM timer's period is LEDC's for its frequency to the tick (`zbc_mcpwm_peak`). Rounded to the
hertz instead, a 4882 Hz light on it slid past LEDC lights at 9765 Hz 1.8 times a second, which
lights sharing a power supply can show as flicker.
`mc_start_locked` makes and deletes a 160 MHz timer before any other: the driver's group clock
divider is set by the first timer and shared, and that timer fixes it at 1, so each later timer is
divided by its own divider alone, as `zbc_mcpwm_peak` counts. IDF 6's driver defaults to 1 anyway;
IDF 5's 2 refused a later timer or ran it at a resolution its counts were not worked out for, and
the timer keeps the plan from depending on the default. `mc_set_timer_locked` remakes a unit's
timer only after the old one has stopped at its zero: one remade while the old still ran keeps the
old divider.

### Shared radio

Wi-Fi and Zigbee share one antenna. `esp_coex_wifi_i154_enable()` must be called (the updater
calls it too). Leave the 802.15.4 coexistence priorities at their defaults outside `radio_coex.c`:
listening raised for good cuts Wi-Fi off until a restart. That file raises them for a send, an energy
scan, and 25 ms of listening after each acknowledged Zigbee send, when the answer is due, together
with the acknowledgement of what comes in then: raised alone, listening takes in frames that Wi-Fi
does not let the hub acknowledge, and the device repeats them. Those windows are capped at a fifth
of the time (`listen_open`, host-tested by `test_listen`), and without a timer to end one it does not
open. Keep
`CONFIG_ESP_PHY_RF_CAL_FULL`, channels 1-13 and `CONFIG_LWIP_DHCP_DOES_NOT_CHECK_OFFERED_IP`.
`docs/development.md` explains each one.

### Zigbee SDK

The build uses esp-zigbee-lib 2.1.1, whose API is `ezb_*`. Most online examples use the 1.x
`esp_zb_*` API, which does not apply here. The reference is
`managed_components/espressif__esp-zigbee-lib/include/ezbee/`. esp_matter is pinned to 1.6.1~1
(1.6.1, the release built against IDF 6.0.2, with fixes).

### Host-test regions

Code under test is extracted at test time from between `/* >>> host-test region: NAME <<< */` and
`/* >>> end host-test region: NAME <<< */` markers, never copied. Moving or renaming a marker
breaks `make -C test`. To test more code: mark the region, add it to `REGIONS` and a
`FROM_<name>` line in `test/Makefile`, add a test target, and `#include "<name>.inc"` against stubs.
Regions inside `.cpp` files must stay plain C (no namespaces), because they compile as C on the
host.

### Web UI

- `main/www/index.html` is the shipped artefact and is committed, so firmware builds never need
  Node. Rebuild and commit it with every UI change. Even comment edits can change Tailwind's output.
- The gzipped page must stay at or under 150 KB (`web/scripts/size-check.sh`, same zopfli as
  CMake). No bits-ui and no tailwind-merge. `cn` is plain `clsx`, so a component's classes and a
  caller's `class` must never set the same property (`web/test/classes.test.ts`).
- `src/lib/components/ui/*` were generated by shadcn-svelte and then hand-edited. Do not re-run
  `npx shadcn-svelte add` over them.
- `pchip.ts`, `curves.ts`, `colorspace.ts`, `adaptive.ts`, `tz.ts` and `threadota.ts` mirror C code. The C is the
  authority; change both sides together and keep the web tests matching the C host tests.

## Debugging on hardware

Opening the serial port resets the board, so diagnostics go through `GET /api/status`: the radio
counters (`cmd_undelivered`, `cmd_slow`, `corrections`, ...; read them as rates), and `last_crash`
from `crash_log.c`. Decode crash addresses against the matching `build/elixcon_light_hub.elf`,
subtracting one from `ra` and each `stack` entry (see `docs/development.md`). A `Stack protection
fault` with `guard.sp_in_bounds` true is the stack guard's false alarm (esp-idf#14456), not an
overflow: do not grow a stack for it. `sdkconfig.defaults` turns the guard off for that, so only
older builds record one, and FreeRTOS's canary reports a real overflow as an abort.
`CONFIG_ZBC_CRASH_TEST` enables a test crash via `POST /api/restart`, `CONFIG_ZBC_HEAP_WATCH`
records per-request heap lows, and `CONFIG_ZBC_STACK_WATCH` each task's deepest stack use. Measure
with it before making a task's stack smaller, or its work deeper (`docs/development.md`).
