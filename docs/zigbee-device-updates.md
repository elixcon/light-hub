# Updating Zigbee devices

A lamp, plug or remote that supports ZCL OTA Upgrade can get new firmware from the coordinator. Open
the device on the page and press *Check for updates*. The page reads the [Zigbee2MQTT OTA
index](https://github.com/Koenkk/zigbee-OTA) from GitHub and picks the newest image for the device's
manufacturer code, image type, model and current version. When you press *Install*, the page hands
that firmware's URL straight to the coordinator, which streams the file on demand using HTTP/HTTPS
`Range` requests through a small buffer in its RAM. So images of any size work (including large Hue
lamp images over 512 KiB), and you can close the browser tab as soon as the update starts.

*Install from a file* takes an `.ota` or `.zigbee` file from your computer instead: the browser
strips any vendor wrapper locally, sends the 56–69 byte OTA header to the coordinator, and pushes
the parts it asks for into the same buffer (keep the browser tab open until the transfer finishes).

<img src="images/zigbee-device-update.jpg" width="320" alt="A lamp's device card after Check for updates: a newer image is available to install">

## How an update runs

The coordinator never holds a whole image. It has a ring buffer in RAM, at most 16 pieces of 1 KiB,
for the part the device is reading. When a URL update starts, an on-demand fetch task pulls the
start of the file, strips any signing wrapper (such as IKEA's `NGIS` prefix), checks the OTA header
against the index entry, and notifies the target device. As the device requests blocks over Zigbee
(~180 B/s to 1.5 KiB/s), background `Range` fetches refill the ring ahead of the read cursor, some 9
KiB at a time, and the last piece behind it is kept for radio retries. If a fetch is still in flight
when a block is requested, the coordinator holds the request briefly and answers ZCL `WAIT_FOR_DATA`
(`0x97`) if needed, so the client retries smoothly.

The buffer exists only while it is used. Each piece is given back once the device has read past it,
and all of it when the download ends or is cancelled, or when the device has asked for nothing for
two minutes. A device that comes back later, such as a remote that slept, waits a few seconds until
the part it wants is fetched again.

An image is given to one named device only. Every other device that asks is told there is none, so
an active stream never updates a whole house by accident. *Install* sends that device an Image
Notify, and the device then fetches the image block by block over Zigbee. That takes a quarter of an
hour or more. The device keeps working until it restarts onto the new firmware at the end.

Wi-Fi and Zigbee share one antenna, so an open page slows the download: a device whose request is
lost can wait ten seconds before it asks again. While the coordinator fetches and sends an image
itself, the page therefore asks for news every 10 seconds instead of every 2, and the progress bar
moves in larger steps. Closing the page is still the fastest.

The coordinator learns what firmware a device runs from the device itself. A lamp's OTA client
attributes are read when it joins, *Check for updates* asks the device again first, and every Query
Next Image a device sends says it too. A device that has finished a download is asked again over the
next eight minutes, because it may restart onto the new firmware without joining again. *Ask all
devices to check* in *Settings* broadcasts a notify so that listening devices report their versions.
Asking installs nothing.

### Not while a Matter device is paired or a Thread device is updating

Pairing a Matter device over Bluetooth needs most of the free memory, and so does downloading over
HTTPS; [Thread device updates](thread-device-updates.md) also share the same RAM streaming ring.
The coordinator therefore does one at a time:

- While an image is being fetched or a device is downloading one, pairing and Thread device updates
  are refused with `409`. Wait for the update to finish, or cancel it and try again some seconds
  later.
- While a pairing or a Thread device update runs, a new Zigbee update is refused with `409`. A
  Zigbee update that is only waiting for its device, or whose device stopped asking more than two
  minutes ago, does not stop a pairing. If the device asks during the pairing, it is told to wait
  and goes on afterwards.

## Remotes

A battery remote is updated the same way, with a button press. It sleeps, and a message for it waits
at its parent for only a few seconds, so the coordinator sends the notify again whenever it hears
from the remote over the next ten minutes, which means whenever one of its buttons is pressed.
*Check for updates* (*Ask it*) waits for that press. After *Install*, press a button once more. The
press also does whatever that button is set up to do. Because URL updates are pulled directly by the
coordinator, the browser does not need to stay open while waiting for a sleepy remote.

A remote that never answers either has no OTA client or ignores the notify. It may still ask by
itself, typically once a day, and is then served if it is the named device. For example, an older
Aqara wireless switch never picks the notify up.

## When a device does not update

- `ota` in `/api/devices` is an object for every Zigbee device, with each field `null` until the
  device has reported it since the coordinator started.
- `GET /api/status` has `zigbee.ota`: `state` (`idle`, `fetching`, `ready`, `serving`, `stalled`,
  `finished`, `failed`), `source` (`"url"` or `"push"`), `ring` (the buffer's bytes of RAM, 0 while
  there is none) and `buffered` bytes, `fetches` / `fetch_errors` / `wait_responses`, the `image`, the `target`, the
  `transfer` with its `offset` and `size`, and `last_query` with the answer the last asking device
  got. Look there first.
- For a remote, `waiting` lists what it is being asked, and `notifies_delivered` /
  `notifies_undelivered` tell a remote that got the question and ignored it apart from one that
  never picked it up.

## What is checked

For URL streams, the coordinator verifies HTTPS certificates against the ESP-IDF root CA bundle,
validates `Content-Range` and `ETag` consistency across every `Range` request, checks the unwrapped
OTA header against the index entry's manufacturer code, image type, file version and size, and
refuses HTTPS-to-HTTP redirects. The Zigbee device also verifies the complete image itself before
switching to it.
