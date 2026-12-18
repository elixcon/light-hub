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

## To v0.7.0 and later without a cable

v0.7.0 is larger than the `app` partition every release from v0.3.0 to v0.6.1 has, and an updater
from those releases cannot change the table. v0.6.1 exists to get past that. It is v0.6.0 plus the
new table, which makes it trust the updater of v0.7.0:

1. Download a backup, and install v0.6.1 as usual. `/api/status` then says `"layout": "old"`.
2. Replace the updater with `elixcon_light_hub_updater-v0.7.0.bin`: *Settings → Firmware → Replace
   updater*, or `curl -H 'Expect:' -F 'file=@elixcon_light_hub_updater-v0.7.0.bin'
   http://<box>/api/updater/image`. The coordinator keeps running while it writes and checks the
   image. A connection lost halfway leaves `"updater_valid": false`, and the coordinator then refuses
   to hand any update to that updater until it is uploaded again.
3. *Settings → Firmware → Restart through the updater*, or `POST /api/updater/run`. The updater
   recognises the old table as this project's own, moves the coordinator down to `0xD0000`, writes
   the new table and starts the coordinator, which comes back with `"layout": "current"`. Do not cut
   the power meanwhile: while the table is written, that could turn this into a cable job.
4. Install v0.7.0 as usual.

Keep to the order. v0.6.0 and older write a v0.7.0 updater if they are given one, but then refuse to
hand anything to it until their own is back. Given v0.7.0 itself, their updater notices only after
writing over the coordinator that it does not fit. The lights then stay off until v0.6.1 is uploaded
to the updater, which stays reachable over Wi-Fi. v0.6.1 refuses such a file before anything is
written.

Between steps 3 and 4 there is no room for Zigbee device firmware, so devices cannot be updated
then. A Light Node needs none of this: v0.7.0 fits its old table.
