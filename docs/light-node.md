# Light Node

A Light Node is a second firmware for an ESP32-C6: a Zigbee end device that drives wired lights and
buttons, for a place a hub's wires do not reach. It joins a hub's network, and the hub treats its
lights as ordinary lamps and its buttons as a remote's keys. It has no rooms, curves, rules or Matter
of its own, because the hub has them.

## What it does

| | |
|---|---|
| Lights | Up to 3 wired lights: on/off, dimmable, tunable white with two or three channels, or an [LED strip](wired-lights.md#led-strips) (two of those at most). The same code as a hub's [wired lights](wired-lights.md), and the same overheat hold |
| Buttons | Up to 8 wired buttons or switches. Each is a key on the hub's Remotes page, set up with the hub's rules |
| Without the hub | A button can toggle one of the node's own lights while the hub cannot be reached |
| Wi-Fi | Off in normal running. It comes on only to configure the node |
| Radio | An end device whose receiver stays on, so a command reaches it at once |

A tunable white light fades up from dark as a filament does: warm at first, reaching its colour as it reaches its
brightness. So one set cold last time does not start cold when it next comes on warm.

An LED strip on a node is a colour lamp to the hub, and takes a [gradient](lighting.md#gradients) and an
[effect](lighting.md#effects) from it in the format a Hue gradient lamp takes them. The hub reads both back the same
way, so the strip's page there says when the node shows them. The node's own page has the *Gradient* card too, and
a colour temperature slider and the effects in *Try it*, for trying the strip while it is being set up.

A ring of SK6812 RGBW LEDs, for example: kind *LED strip*, its data pin and LED count, order GRB, *RGBW*, the white
LED's kelvin from its label (2700 K for warm white), and a range of 1800 to 4000 K. Its shape is *Ring, closed loop*,
and *First colour at LED* turns it to where a gradient should start. See [rings](wired-lights.md#rings) and
[calibration](wired-lights.md#calibration). The hub learns a light's colour temperature range, and whether it is a
strip, when the node next starts on Zigbee, which it does when its Wi-Fi closes.

The limit of 3 lights is the hub's: it stores four endpoints per device, and the buttons take one.

Only the node's firmware is its own. It uses the same partition table and the same updater as a hub.

## Power

Wi-Fi, the web server and mDNS do not start in normal running, there is no routing, and the CPU runs
at 80 MHz rather than 160 MHz. The receiver is always on, though, and it is most of what the chip draws.
Expect a saving against a hub rather than a low-power device: going further needs a sleepy end device,
whose lights answer only when it next polls. **None of this has been measured yet.**

## Installing

Build it, then flash it over USB like a hub:

```sh
idf.py -C node build
idf.py -C node -p /dev/cu.usbmodem* flash
```

On a Seeed XIAO ESP32-C6, set its [antenna switch](radio.md#antenna-switch) on the node's *Settings* page first.

Its release files are named `elixcon_light_node-<version>`. On a board that is already a hub, its stored
lights and Wi-Fi network are kept and its Zigbee network is forgotten, so the first boot starts unpaired.
The light table keeps its first 3 lights: **take a configuration backup first if the board has more.**

The updater refuses a hub's image on a node, or a node's on a hub, because each would start on the other's
stored network. To convert a running board, add `?variant=any` to the upload:

```sh
curl -H 'Expect:' --retry 6 --retry-delay 5 --retry-all-errors \
     -F firmware=@elixcon_light_node.bin 'http://<address>/update?variant=any'
```

An updater older than this one has no such check. Going back the other way, press **Leave network** on the
node's page first, or the hub starts on the node's stored network.

## First run

A new node has no Zigbee network, so it does two things at once:

1. It opens Wi-Fi: its stored network if it has one, otherwise its setup hotspot, whose page is the usual
   captive portal.
2. It tries to join a network about every 30 seconds.

Add your lights and buttons on its page. Then on the hub's *Lights* page press **+** and **Pair a light**. It joins
within half a minute, and Wi-Fi closes two minutes after the page was last used. On its setup hotspot it turns Zigbee
off again about 45 s after joining, when the hub has read what it is, so that phones can use the hotspot.

A node joins **any** Zigbee network that is open for pairing, so do not leave yours open near a neighbour's.

## Configuring it later

On the hub, open one of the node's lights, or the node under Remotes, and press **Open Wi-Fi to configure
it**. The node restarts onto Wi-Fi, which blinks its lights for about a second and brings them back as they
were, as every restart does except a crash or a power cut. The hub then shows a link to its page. Asked again while its
Wi-Fi is open, the node keeps it open for another 15 minutes and does not restart. The modes are:

| Situation | Wi-Fi | Zigbee |
|---|---|---|
| Paired, normal | off | on |
| Asked by the hub, a network stored | on that network | on |
| Asked by the hub, no network stored | setup hotspot | off, since a listening receiver blocks hotspot clients |
| Unpaired | stored network or hotspot | looking for a network |
| A wired button pressed ten times, 0.5-2.5 s apart | setup hotspot | off |

Wi-Fi closes after 15 minutes without a request, or at once with **Close Wi-Fi now** on the page. The page keeps it open
only while it is in view: a tab left in the background stops asking, though one left showing on a screen does not. The exception is
ten presses on a node with a network stored: that hotspot closes after 10 minutes, used or not. While somebody is
using its page it waits a minute at a time, up to 30 minutes. Ten presses is the way back in when the hub is gone. Five open the node's page to everyone for two minutes, as on a hub. Neither
does anything to the hub's own lock, which a node's buttons cannot open.

## Giving it away

**Forget this network** in the Wi-Fi section takes the stored network off the node. It goes back to Zigbee alone, and the
next time the hub asks it to open Wi-Fi it opens its setup hotspot instead.

**Factory reset** erases its lights, buttons, name, Wi-Fi network, access keys and Zigbee network, and it starts as new.
Remove it from the hub as well. It also works from the setup hotspot, unlike a hub's, because it needs no Zigbee network:
the flash is erased at the start of the next boot.

## Buttons and the hub

A press goes to the hub, whose rules decide what it means. On the hub's Remotes page the node is a remote, and
each button is a key, found by pressing it: *Key 0* to *Key 7*, and the button's page on the node says which. A click goes out as the button comes up, and a press that follows within
0.3 s makes a double, as on a hub's own buttons. A key with double-press rules waits those 0.3 s before it acts on a
click, and one without acts at once and takes two quick taps as two presses.

A button can name one of the node's lights to toggle when the hub cannot be reached. Set it on the button's
page on the node. While the hub is out, the first press takes a few seconds (6.4 s measured) because the node
is still trying to reach it, and later presses are immediate (about 30 ms). When the hub comes back, the first
press still toggles at the node, which is how the node learns the hub is back, and later presses are the hub's
again. Pressed again before the first press has given up, the light toggles once, for the last press. Only short presses and switch flips work this way. A hold does nothing while the hub is out.

## Updating it

Open Wi-Fi as above, then use **Update firmware** on its page, or curl the file to it like a hub. It restarts into
its updater and comes back on Wi-Fi, so the page sees the update finish. A new image that never gets onto Zigbee or
Wi-Fi rolls back to the updater, which stays reachable and takes another file.

## What is measured, and what is not

From a node on a test board, under a hub on the same desk:

- A press through a hub rule to the node's own light: 111 ms.
- PWM at the 80 MHz CPU: exact, 9765.6 Hz, as at 160 MHz.
- The hotspot while still looking for a network, from a laptop. With a bad stored network being retried as well: 144
  requests in a row, none failed, 27 ms typically, with a pause of 2-3 s about every 32 s while it looks. As a new node
  with no network stored: 144 requests, 0 failed, 27 ms typically, with 4 pauses of up to 3.4 s.
- Choosing a parent: after a restart a node asks for a strong one and steps down about every 6 dB, which takes about
  2.7 s a step. It chose the hub at -39 dBm over the plug at -47 dBm on all of 9 boots, joining 5.6-10.7 s after each;
  without this it landed on either. A first join has no such demand. `zigbee.parent` in `/api/status` shows the result.
- Losing the router it hangs on: the node notices after 8 minutes without an answer, then looks for its network every
  30 s and joins again through whoever answers. With the hub off and the limit at 2 minutes for the test, it was back
  through the plug 36 s after noticing, and the hub reached it there once it was on again. With nobody answering it
  stays as it is, and a hub that comes back finds it at once.
- A quick double press on real switches: the hub heard the second press 117 and 207 ms after the first click.

Open:

- **Gradients and effects have not been sent to a node by a hub.** On a node with a ring of 16 SK6812 RGBW LEDs they run
  from its own API. The frames between hub and node are checked against each other in the host tests
  (`test/test_nodezcl.c`). Whether the Zigbee stack hands a node the frames of Philips' cluster, and acknowledges them,
  is first seen with a node that is paired.

- **Slow and lost commands come and go, and the cause is not known.** Through a TS011F plug, 32 % of 40 on/off commands
  had their acknowledgement delayed by about 1.6 s in one run, which holds that endpoint's next command back. In about a
  minute of real button use 2 commands went undelivered and 10 were slow, and by the hub's record one press changed
  nothing for about 11 s. Later the same evening, about 640 commands through that plug had none slow, however the node
  reported and with the hub's page polling at four times its rate. With the hub as the parent, 0 of 142 were slow, but
  not at the same time, so that does not prove the parent is the cause. Interference on the Zigbee channel would fit,
  and was not shown.
- **Asking a node to open Wi-Fi just after the hub restarts** was lost once, about 20 s after a restart: the hub answered
  `202`, the node stayed on Zigbee, and its Wi-Fi state stayed off. Asking again two minutes later worked. Another time,
  about a minute after a restart, the hub answered `502` and the node opened Wi-Fi anyway. The cause has not been looked
  into.
- **A node in its hotspot can show as online on the hub.** With Zigbee off, the hub showed the node offline at first,
  then online from about 4 minutes in until the node came back at 10 minutes. The link quality it listed changed at the
  same moment, which fits a neighbour scan listing the node, but that was not confirmed. `node_wifi` said `hotspot`
  throughout, so read that rather than `online`.
- **Current draw** has not been measured.
- The overheat sensor cannot be set on the node's page yet. A board that was a hub keeps its setting.
