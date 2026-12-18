# Firmware updates

After the first USB flash, the coordinator updates itself over the network. Use *Settings → Update
firmware* on the page, which shows a progress bar and reconnects by itself after the restart, or
upload the file with curl:

```sh
curl -H 'Expect:' --retry 6 --retry-delay 5 --retry-all-errors \
     -F 'file=@build/elixcon_light_hub.bin' http://zigbee.local/update
# Update Successful!
```

The upload is the one ESPHome's `web_server` OTA platform uses, so the file and the request have the
same shape as for any ESPHome device.

The file is a plain application image: `elixcon_light_hub-<version>.bin` from a release or
`elixcon_light_hub.bin` from `build/`, what ESPHome calls `firmware.ota.bin`. A merged `*-factory.bin` (bootloader first) is refused, with
`X-Ota-Error` saying why. Both start with the same `0xE9` magic byte, and only the app descriptor
tells them apart.

## Why curl needs the retry flags

The coordinator runs from its only app partition and cannot overwrite it. So the first attempt
restarts it into the updater, a small second firmware, and answers `503` with `Retry-After`. curl
waits and sends the file again, this time to the updater, which installs it and starts the new
coordinator. The whole command takes under a minute, and for about a minute of that the lights do
not respond. The page does the same handover by itself.

Once the coordinator is [secured](access.md), add the key: `curl -H 'Expect:' -H 'Authorization:
Bearer K7M2Q-9XH4T-R3WZP-6NBVA' --retry … -F 'file=@…' …`. The updater accepts the same keys, and a
browser signed in to the coordinator is signed in to the updater too.

`-H 'Expect:'` saves a second. curl announces `Expect: 100-continue` for bodies over 1 KiB, and
`esp_http_server` does not handle it, so curl waits out its own one-second timeout before it sends
anything. Browsers never send the header, so the page is not affected.

## When a new image does not work

A freshly uploaded image boots once on trial, and so does the first boot after a USB flash. It is
confirmed once the coordinator has been on Wi-Fi (its stored network, or a new one entered on the
setup page), or after five minutes, so a coordinator that has fallen back to its setup hotspot for a
good reason is not rolled back at the next power cut.

A build that cannot get onto the network is undone by the bootloader, and it goes back to the
updater, not to the previous firmware: there is room for only one copy of the coordinator. The
updater stays reachable at the usual address, says why it is running, and takes another upload.
Until it gets one, the lights, Zigbee and Matter are off.

An update that is started with no file following goes back to the coordinator by itself after ten
minutes.

## Going back to an older version

An update over the network leaves the bootloader alone, so an older coordinator can be uploaded the
same way as a newer one. The firmware is now built with ESP-IDF 6, and Espressif's bootloaders start
images from their own or a newer ESP-IDF, not from an older one. A board that got its bootloader from
a USB flash or a conversion of an ESP-IDF 6 build therefore stays on ESP-IDF 6 builds. A board that
has only ever been updated over the network still has its older bootloader, which runs both.

The updater refuses a coordinator, and the coordinator refuses an updater, from an older ESP-IDF
than the bootloader's, before writing anything. `X-Ota-Error` (or `error` for `/api/updater/image`)
names both versions. Bugfix releases count as the same ESP-IDF, so a v6.0.3 bootloader takes a v6.0.2
build, and a v6.1 one does not take a v6.0 build. To go back further, flash the older release's USB zip,
bootloader included.

Two things that changed after v0.3.1 do not go back with the firmware:

- The devices are stored as a record each, which an older coordinator does not read: it starts
  with no devices, and it refuses a backup made after the update. Download a backup before
  updating; an older coordinator restores that one.
- Matter has room for 44 endpoints. A coordinator with fewer cannot read the list the bridge
  stored, and every room and shared device would come back as a new accessory in each controller.

## Partition table changes

A change to the partition table normally needs a USB flash: `idf.py -p /dev/cu.usbmodem* flash`, or
`write_flash @flash_args` with the files from a release. Never use `erase-flash`. The data
partitions keep their offsets and sizes on purpose, so the paired devices, their names, the rooms,
the curves, the keys and the Wi-Fi credentials all survive a flash. It writes the bootloader, the
table, the updater and the coordinator. `idf.py updater-flash` writes only the updater.

Earlier versions kept a 1 MiB `updater` (putting `app` at `0x120000`) and/or a `zb_ota` partition
behind `app` for Zigbee device firmware. Zigbee OTA is streamed through RAM now and the updater fits
in 704 KiB (`0xB0000`), so `app` starts at `0xD0000` and has 3.19 MiB (3,264 KiB).

| On the flash | Versions | To the current table |
|---|---|---|
| 512 KiB `zb_ota`, 1 MiB `updater` | v0.3.0 to v0.6.1 | without a cable, by way of v0.6.1: [From v0.6.1 or older](#from-v061-or-older) |
| 32 KiB `zb_ota`, 1 MiB `updater` | development builds after v0.6.0 | without a cable, in the three steps below |
| 1 MiB `updater`, no `zb_ota` | development builds before the 704 KiB updater shrink | without a cable, in the three steps below |

1. Install the new coordinator as usual (if it still fits your old `app` partition). It runs on the
   old table as on the new one, and `/api/status` says `"layout": "old"` with `"layout_reclaim_kb"`
   showing how much `app` gains.
2. Replace the updater with `elixcon_light_hub_updater.bin` from the same build: *Settings →
   Firmware → Replace updater…*, or `curl -H 'Expect:' -F
   'file=@build/updater/elixcon_light_hub_updater.bin' http://<box>/api/updater/image`. The
   coordinator keeps running while it writes and checks the image. A connection lost halfway leaves
   `"updater_valid": false`, and the coordinator then refuses to hand any update to that updater
   until it is uploaded again. The same happens with an updater from a build with a different
   partition table, which would not recognise the flash; `updater_problem` says which.
3. *Settings → Firmware → Restart through the updater*, or `POST /api/updater/run`.
   The updater recognises the old table as this project's own, relocates the installed `app`
   downward in-place to `0xD0000` when `app` moves earlier, verifies it, writes the new table at
   `0x8000` and starts the coordinator, which comes back with `"layout": "current"`. Writing the
   table is one flash sector, and it is the only step a power cut could turn into a cable job
   (a power cut during the app relocation leaves the updater intact and reachable on Wi-Fi for a
   fresh upload).

The updater only ever rewrites a table whose data partitions and `updater` offset match the new one,
with `updater` equal or smaller and `app` contiguous behind it (`cv_relayout_plan`, host-tested).
It leaves anything else alone.

### From v0.6.1 or older

The coordinator since v0.7.0 is larger than the `app` of every release from v0.3.0 to v0.6.1, and
those before v0.6.1 hand over to no updater with another table. v0.6.1 is v0.6.0 plus the trust in the
new table, and gets a hub across without a cable:

1. Download a backup, and install `elixcon_light_hub-v0.6.1.bin` as usual.
2. Replace the updater with `elixcon_light_hub_updater-v0.7.0.bin`, as in step 2 above.
3. Restart through the updater, as in step 3 above. v0.6.1 comes back with `"layout": "current"`.
4. Install `elixcon_light_hub-v0.7.0.bin` as usual.

Keep to the order. A coordinator before v0.6.1 does write a v0.7.0 updater, but then hands nothing to
it until its own is back. And its updater notices only after writing over the coordinator that v0.7.0
does not fit: the lights stay off until v0.6.1 is uploaded to the updater, which stays reachable over
Wi-Fi. v0.6.1 refuses such a file before anything is written.

A USB flash with the release's USB zip does the same in one step, and keeps everything stored as well.
A Light Node needs neither: its v0.7.0 fits the old table, and the three steps above reclaim the rest.

This was run on an ESP32-C6 from the published v0.6.0, with every stored setting the same afterwards.
