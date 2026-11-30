# Converting a Shelly or ESPHome device

> [!WARNING]
> **Have a UART recovery path ready before converting a Shelly.** OTA conversion has been tested
> end-to-end on a **Shelly 1 Mini Gen4** (`Mini1G4`, from factory `1.5.99-g4prod1` via stock `2.2.0`);
> other Gen4 models have not been tested yet. A conversion that goes wrong can leave the unit unable
> to start, and the only way back is its UART. Do not start unless you are prepared to open the unit
> and flash it over serial:
>
> - a USB-to-serial adapter with 3.3 V logic, wired to the unit's TX, RX, GND and 3.3 V pads;
> - the ESP32-C6's boot pin, GPIO9, held to GND while the unit powers up, which starts the chip's
>   ROM bootloader instead of the firmware;
> - **the unit disconnected from mains the whole time.** Many Shelly units have no isolation between
>   mains and their low-voltage side, so power it only from the adapter's 3.3 V while it is open.
>
> With that wired, save the whole flash before converting: `esptool.py --chip esp32c6 -p <port>
> read_flash 0 0x800000 shelly-backup.bin` (8 MB on a Gen4). Writing it back with `write_flash 0x0
> shelly-backup.bin` returns the unit to exactly what it shipped with. Over UART the unit is an
> ordinary ESP32-C6, so the [factory image](../README.md#from-a-release) installs the coordinator
> on it as on any blank board.

Two kinds of ready-made ESP32-C6 hardware can be turned into a coordinator over the network, without
opening them. Both conversions erase the original firmware.

## A Shelly Gen4 on its own firmware

> [!NOTE]
> Confirmed end-to-end over OTA on a **Shelly 1 Mini Gen4** (`Mini1G4`, factory `1.5.99-g4prod1` →
> stock `2.2.0` → updater → Convert → coordinator). Other Gen4 models follow the same layout but
> have not been tested yet; read the [recovery warning above](#converting-a-shelly-or-esphome-device)
> before you start.

A Shelly Gen4 (ESP32-C6, 8 MB) on stock firmware 2.0.1–2.2.0 takes third-party firmware through its
own OTA updater. The package starts from Shelly's own firmware zip, replaces `boot` with our
bootloader (`min_version: 1.0.9`, so the installer writes it over Shelly OS loader 1.0.3), moves
Shelly's untouched partition table to `0x8000` where our bootloader reads it, clears `otadata`, and
places the updater in `app_0`. The unit then starts as the updater, which converts the flash the
same way it converts an ESPHome device. Because `app_0` (`0x20000`) is already where our factory
partition starts, nothing is copied.

1. Ask the unit what it is: `curl http://<ip>/rpc/Shelly.GetDeviceInfo`. `app` is its hardware code
   (`Mini1G4`, `S1G4`, ...; a unit switched to Shelly's Zigbee firmware reports a `*ZB` code, which
   still matches `<code*>`).
2. Point Shelly's UDP debug log at a machine on your network so you can verify the target slot and
   watch every step of the install:
   `POST http://<ip>/rpc/Sys.SetConfig` with `{"config":{"debug":{"udp":{"addr":"<host>:5140"}}}}`
   (if that address was already set, set it to `null` first and then back again so the startup line
   is emitted), and listen on UDP port 5140. Look for `Storing core dumps to app_0`. Do not rely on
   `slot` in `Shelly.GetDeviceInfo` alone.
3. Fetch the official firmware package Shelly would install on it:
   `curl -sk https://updates.shelly.cloud/update/Mini1G4` answers with a `.stable.url` to download.
   - If step 2 showed `app_1` — or did not name an app slot (for example `Not storing core dumps` on
     factory `1.5.99-g4prod1`, which keeps the Zigbee variant in slot 1) — or the unit is on an
     older factory firmware such as `1.7.99`, flash that official stock zip first via
     `Shelly.Update?url=http://<host>:8000/<stock.zip>` (a plain `Shelly.Update` without a URL does
     nothing if the unit is already on the latest version).
   - After any reboot or stock update, **wait at least 2 minutes** (`Sys.GetStatus` `uptime >= 120`)
     before starting the next update: Shelly OS refuses `Shelly.Update` with `"Not committed"` for
     about 90 s after boot. Re-check step 2 to confirm `Storing core dumps to app_0`.
4. Build: `idf.py build`, then `python3 tools/make-shelly-zip.py --stock-zip <that zip>`. The script
   patches the official manifest in place, checks our bootloader's header against the stock one,
   refuses anything that would not boot, and prints what each part writes and which of our
   partitions it lands in. Read that before sending.
5. Serve the generated zip over HTTP from a machine the Shelly can reach (for example
   `python3 -m http.server 8000` in `build/`) and trigger the update:
   `curl "http://<ip>/rpc/Shelly.Update?url=http://<host>:8000/<generated>.zip"` (or upload the zip
   on the unit's own firmware web page). Watch the UDP log for these lines in order:
   - `Will write to slot 0`
   - `Boot: cur 010003ff, new 00000000, min 010009ff, update? 1` and `Installing BL ... -> boot(0)`
     (`update? 0` means the installer skipped our bootloader)
   - `PT is being moved from 0x10000 to 0x8000` and `Installing PT ... -> pt(0x8000)`
   - `ota_progress` up to 100 %, then `Update succeeded` / `ota_success`

   `FW signatures: want 07 got 00` and `EFUSE write error ... Bits are not empty` at the end of the
   log are expected and harmless, though installing an unsigned package may permanently set eFuse
   `BLOCK3` bits on units where they are still empty.
6. The unit restarts into our updater and, having no stored Wi-Fi, opens the hotspot `elixcon-XXXX`.
   (If the hotspot does not appear after the soft reset, disconnect the unit from mains for ~30 s
   and power it back on.) Join it, open http://192.168.4.1/, and under *Convert this device* enter
   your network and press *Convert*. It says *go*, writes our partition table and 4 MB bootloader,
   erases what is left of the Shelly firmware and comes back on your network as the updater. Upload
   the coordinator, `elixcon_light_hub-<version>.bin` from a release, to it as usual ([Firmware
   updates](updates.md)), then set up the relay, the wall switch and overheat protection ([A
   converted Shelly](wired-lights.md#a-converted-shelly)).

A package the installer refuses costs nothing, because it writes only after its checks pass. Once it
accepts one, the unit runs this firmware. The way back to Shelly's firmware is the UART pads and the
stock package from step 3, and so is the way out of a conversion interrupted by a power cut.

## A device that runs ESPHome

An ESP32-C6 with 4 MB of flash or more that runs ESPHome can be converted without opening it, as
long as its `web_server` accepts OTA uploads.

1. Upload the updater image (`elixcon_light_hub_updater-<version>.bin` from a release) through
   ESPHome, the same way as any firmware: `curl -H 'Expect:' -F
   'file=@build/updater/elixcon_light_hub_updater.bin' http://<device>/update`. ESPHome restarts
   into it. Nothing is erased yet, and until step 3 a power cut brings ESPHome back.
2. The updater does not know your Wi-Fi, so it opens the open hotspot `elixcon-XXXX`. Join it and
   open http://192.168.4.1/.
3. Under *Convert this device*, check the device and its current partitions, enter your Wi-Fi
   network and password, tick the box and press *Convert*. If the updater first has to move out of
   the way, it says so and restarts. Press *Convert* again.
4. The device rewrites its bootloader and partition table, joins your network and comes back as the
   updater, ready for the coordinator. Upload `elixcon_light_hub-<version>.bin` to it as usual
   ([Firmware updates](updates.md)).

This erases ESPHome for good. For a few seconds in step 3 the bootloader and partition table are
being rewritten, and a power cut then leaves the device unable to start until it is flashed over a
serial cable, which on a Shelly means wiring its pads. Keep the power steady until the page says
*Converted*.

## After converting

A converted device also calls itself `zigbee.local`. If another coordinator is on the same network,
give it a name of its own in *Settings*.
