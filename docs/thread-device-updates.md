# Updating Thread devices

A Matter-over-Thread light or remote joined to the coordinator's own Thread network (such as IKEA
KAJPLATS lights and IKEA BILRESA remotes) can get new firmware from the coordinator. Open the device
on the page and press *Check for updates*. The coordinator reads the device's current software
version over Matter, queries the [CSA Distributed Compliance Ledger (DCL)](https://on.dcl.csa-iot.org)
for newer images matching the device's vendor ID, product ID and applicable version range, and shows
the newest candidate together with any release notes link.

When you press *Install*, the coordinator streams the `.ota` file directly from the vendor's HTTPS
server (over TLS 1.2 or TLS 1.3, using HTTP `Range` requests when the server supports them or a
single sequential `200 OK` stream when a CDN ignores `Range`) through the shared RAM ring buffer
and serves it to the device over Matter OTA Provider + BDX. Images of any size work without a flash
staging partition, and you can close the browser tab as soon as a DCL update has started. A page
that stays open stops refreshing by itself during the download: press *Refresh* at the top to see
how far it is.

*Install from a file* takes a standard Matter `.ota` file (`0x1BEEF11E` header) from your computer
instead: the browser validates its header locally, sends the header to `/api/thread/ota/stream`, and
pushes 1 KiB-aligned slices into the buffer on demand while the device downloads (keep the browser
tab open until the download finishes and the device begins applying it).

Wi-Fi Matter devices and bridged lamps behind external hubs (such as a Hue Bridge) are intentionally
excluded — they stay on their primary ecosystem for firmware updates.

## How an update runs

1. **Self-advertisement on Thread.** The coordinator hosts the Matter OTA Software Update Provider
   cluster (`0x0029`) on Endpoint 0 with an ACL entry on its own fabric allowing local devices to
   query it, and answers OpenThread DNS-SD queries for its own Matter operational service so Thread
   nodes can open a CASE session back to the hub.
2. **Single-target admission.** Like [Zigbee device updates](zigbee-device-updates.md), an active
   image is given to one named local Thread node only. Every other node that queries is answered
   `NotAvailable`, so an active stream never updates other devices by accident.
3. **Announcement and BDX transfer.** Once the start of the `.ota` image is buffered and its header
   is verified against the target node's vendor ID, product ID and software version, the coordinator
   writes itself into the device's `DefaultOTAProviders` list (best-effort) and sends
   `AnnounceOTAProvider`. The device calls `QueryImage`, receives a BDX URI, and downloads the image
   in 512-byte BDX blocks (sized for OpenThread's 802.15.4 buffer budget). A typical 750 KiB bulb
   image transfers in two to three minutes (~5–6 KiB/s), and the device keeps working until it
   restarts onto the new firmware at the end.
4. **Shared RAM ring and radio pacing.** Thread OTA shares the same RAM ring buffer (up to 16 KiB
   for `Range` or browser-pushed streams, capped to a 4 KiB look-ahead window while a `200 OK`
   TLS 1.3 stream is held open so Wi-Fi and Matter PacketBuffers keep enough headroom), fetch task
   slot, and Bluetooth-pairing heap hold as Zigbee OTA (`ota_stream.c`): only one device update
   (Zigbee or Thread) runs at a time, and no Matter pairing can start while a download is active.
   The open TLS stream leaves too little memory for a full answer to a web page. So while a URL
   stream is serving over Thread, `/api/state` answers only how far the update is, and the page
   stops refreshing by itself and says so at the top, with *Refresh* and *Cancel update*. Switching
   a light or a room still works, but the page learns only after the update what the lights did. A
   page opened or reloaded during the update shows nothing but the progress. The exception is Zigbee
   pairing: while that is open, answers are full. *Settings → Thread device firmware* shows the
   active or last transfer.
   A block that cannot be sent, usually for want of memory, is tried again every second for up to a
   minute.
5. **Verification and confirmation.** When the device finishes BDX download, it verifies the image
   signature/digest itself, sends `ApplyUpdateRequest`, receives `Proceed`, reboots onto the new
   firmware, and confirms via `NotifyUpdateApplied` (or when its subscription reconnects and
   `SoftwareVersion` is read back).

### Not while a Matter device is paired or a Zigbee device is updating

Bluetooth Matter pairing and HTTPS firmware streaming each need most of the free heap, and Zigbee
and Thread updates share the same RAM ring buffer. The coordinator therefore runs one at a time:

- While a Thread update is fetching or serving, Matter pairing and Zigbee device updates are refused
  with `409`.
- While a Matter pairing or a Zigbee device update is active, starting a Thread update is refused
  with `409`. Wait for it to finish, or cancel the active update first.

## Sleepy Thread remotes (ICD)

Battery-powered Thread remotes such as IKEA BILRESA sleep between presses. If a remote's firmware
version is not yet known after a reboot, pressing *Ask it* arms a 10-minute wake-read and prompts
you to press one of its buttons. After pressing *Install*, press a button once more so the remote
wakes and receives `AnnounceOTAProvider`; the coordinator retries the announcement whenever the
remote wakes over the next ten minutes (throttled to at most once every 15 seconds).

## Diagnostics and security checks

- `ota` in `/api/devices` is an object with `"protocol": "matter"` for every local Thread light or
  remote (`software_version`, `software_version_string`, `hw_version`, `has_requestor`,
  `update_possible`, `update_state`, `update_progress`, `read_s_ago`, `queried_s_ago`), and `null`
  for Wi-Fi or bridged Matter devices. If `update_state` is stuck outside `"idle"` (for example
  after an interrupted earlier download), Matter's OTA Requestor ignores new announcements until its
  watchdog expires or the device is power-cycled.
- `GET /api/status` and `GET /api/thread/ota` expose `thread.ota`: `state` (`idle`, `fetching`,
  `ready`, `serving`, `stalled`, `applying`, `finished`, `failed`), `source` (`"url"` or `"push"`),
  `ring`, `buffered`, `fetches`, `fetch_errors`, `wait_stalls`, `send_retries`, `send_error` (the last
  CHIP error of a send, `null` for none), `image`, `target`, `transfer` (`offset`, `size`,
  `block_size`), `check` (last CSA DCL lookup), and `last_query`.
- For URL streams, the coordinator verifies HTTPS certificates against the ESP-IDF root CA bundle
  (over TLS 1.2 or TLS 1.3), refuses HTTPS-to-HTTP redirects, checks `Content-Range` and `ETag`
  consistency across `Range` fetches (or `Content-Length` on sequential `200 OK` servers), and
  validates the Matter `.ota` header's `VendorId`, `ProductId`, `SoftwareVersion`, `PayloadSize`,
  and `TotalSize` before offering the image. The Thread device also cryptographically verifies the
  complete image itself before applying it.
