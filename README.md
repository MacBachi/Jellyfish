# JellyFloatOS

[![Build firmware](https://github.com/MacBachi/Jellyfish/actions/workflows/build-firmware.yml/badge.svg)](https://github.com/MacBachi/Jellyfish/actions/workflows/build-firmware.yml)
[![Latest release](https://img.shields.io/github/v/release/MacBachi/Jellyfish?label=release)](https://github.com/MacBachi/Jellyfish/releases/latest)
[![License: MIT](https://img.shields.io/badge/license-MIT-blue.svg)](LICENSE.md)

Firmware for a bloom of audio-reactive, WLAN-synchronised LED jellyfish on the Raspberry Pi Pico 2 W.

![JellyFloat jellies](images/jellyfloat.png)

> **Origin and credit.** JellyFloatOS started as a fork of the Sheffield-by-the-Sea EMF2026 Jellyfish,
> **https://github.com/Sheffield-by-the-sea/Jellyfish**, and is continued here as its own project. The idea,
> the design, the 3D models, the circuit board and the original firmware are the work of Alex
> ([Mastodon](https://mastodon.social/@GlitchEngine), [GitHub](https://github.com/AlexJMcIntyre)) and the
> Sheffield-by-the-Sea crew, built for [Electromagnetic Field](https://www.emfcamp.org); the original write-up
> is on [Pimoroni Learn](https://learn.pimoroni.com/article/building-sound-reactive-jellyfish). Nothing here is
> reviewed, endorsed or supported by them. If you want to build the original, start from their repository.

## What it does

- **Sound-reactive and calm modes.** The original noise-field and beat-driven drop modes, plus ten slow, dim
  modes (Breathe, Glimmer, Aurora, Current, Lantern, Moonlight, Drizzle, Fireflies, Swarm, Whisper) and a
  playlist that wanders through them. Every mode change crossfades over one second.
- **A bloom, not a single jelly.** Jellies find each other over WLAN: one becomes the access point, the rest
  join. Display mode, brightness, hue, the animation clock and beats stay in step, and a button press on any
  jelly switches all of them.
- **Per-jelly colours.** The access point hands out colour slots, so palette modes give every jelly its own
  colour and the Swarm mode walks a pulse from one to the next.
- **Remote control three ways.** A web page served by the jelly itself, the JellyFloat iPhone app, or
  plain text lines over UDP from any device on the jelly network, e.g. with `nc`.
- **One firmware for every build.** All seven tentacle headers on the board are driven; headers without a
  strip simply send into nothing.

## Hardware

Everything to build one is in this repository: [3D print files](3D%20print%20files/), the KiCad project and
production files for the control board in [pcb/](pcb/), and the [bill of materials](BOM.md).

| | |
|---|---|
| Controller | Raspberry Pi Pico 2 W (RP2350, CYW43 WLAN) |
| Ring | 96 × WS2812B, 144 LEDs/m strip |
| Tentacles | up to 7 strings of up to 16 WS2812B "fairy wire" LEDs; the original build uses 4 × 12 |
| Loops | 4 × 300 mm LED noodles, PWM-driven |
| Microphone | INMP441, I2S |
| Buttons | 2 × tactile, previous / next mode |

### Pin map

| GPIO | Function | Board header |
|---|---|---|
| 2 | ring data | NeoPix1 |
| 3–9 | tentacle data 1–7 | NeoPix2–8 |
| 12–15 | noodles 1–4 (PWM, via series resistor) | LED1–4 |
| 16 / 17 / 18 | microphone BCLK / WS / DIN | M1 |
| 19 / 20 | button previous / next (active low, internal pull-up) | B1 / B2 |
| 10 / 11 | spare | I2C |
| 23, 24, 25, 29 | WLAN chip, internal to the Pico | |

### Power

All the LED current goes through the Pico's micro-USB socket: on the Jellyboard only VBUS feeds the 5 V
net, one 0.4 mm trace with no copper pour carries it to the eight LED headers, and the `5V`/`GND` pads
beside the ring header are two tiny solder pads on that same trace. So the socket and the trace set the
limit. The Pico datasheet gives no figure for the socket; connector makers rate micro-USB at 1.0 to 1.8 A,
and by IPC-2221 a 0.4 mm trace in 35 µm copper carries about 1.2 A at 10 °C rise and 2 A at 30 °C.

What a jelly draws depends on the mode. WS2812B LEDs measure 34 to 65 mA at full white depending on the
chip generation, plus about 1 mA when dark; the WS2812B-4040 wire of the tentacles is rated 0.24 W (48 mA)
per LED. Full white on the whole jelly, 96 ring and 48 tentacle LEDs, would be 5 to 9 A. No mode does
that. `firmware_cpp/tools/power_sim` runs every mode through the real effect code and sums the current
from the RGB values it produces. At full brightness, four tentacles of twelve LEDs and the Pico's own
80 mA, the peaks are:

| Modes | Peak with 35 mA LEDs | Peak with 60 mA LEDs |
|---|---|---|
| Glimmer, Fireflies, Moonlight, Drizzle | 0.3–0.5 A | 0.4–0.6 A |
| Current, Whisper, Mic field (quiet room) | 0.8–0.9 A | 1.2–1.5 A |
| Aurora, Lantern, Swarm, Palette | 1.1–1.3 A | 1.8–2.1 A |
| Breathe | 1.6 A | 2.6 A |
| Ambient rainbow/deepsea, Palette cycle, SOS, LED channel test | 1.8–1.9 A | 2.9–3.1 A |
| Mic field, loud music | 2.6 A | 4.2 A |

Averages are 60 to 90 % of the peaks; seven tentacles of sixteen add 0.4 to 1.2 A; half brightness
halves nearly all of it. The original builders measured "about an amp" with the original firmware in a
quiet room, which matches the table. So a 2.4 A USB supply into the micro-USB is fine for the dim modes
and, at half brightness, for everything else. For full brightness in the bright modes, or more than four
tentacles, feed 5 V to the ring and the tentacles straight from the supply and let the board carry data
and ground only. A 1000 µF capacitor at the ring's 5 V input and short data leads (the Pico drives 3.3 V
into 5 V LEDs, which usually works but dislikes long wires) save a lot of debugging. Every jelly starts at
20 % brightness (`DEFAULT_BRIGHTNESS`); the `BRIGHT` command and the page's slider change it at runtime,
`BRIGHTNESS_MODIFIER` in `jell_config.hpp` caps it at build time. The filament LEDs ignore that slider
unless the page's switch says otherwise (`DEFAULT_NOODLE_FOLLOW`, `NOODLE 0|1`), so the glow stays put
while the strips go down.

Since 1.2.0 the firmware also limits the current to 1.5 A (`JELL_CURRENT_LIMIT_MA`). It cannot measure
it, the board has no sensor: every frame it estimates the current from the colours it is about to send,
with the cautious figures (60 mA LEDs in the ring, 48 mA in the tentacles), and above the limit
scales the whole frame down evenly. Of the tentacles it counts only what the jelly was told hangs on
it: `TENTACLES <id> <count> <leds>`, the −/+ next to each jelly in the roster of the web page, kept in
the jelly's flash, 4 × 12 until told otherwise. It counts the brightest tentacles, so it does not
matter which headers they hang on, but a jelly with more or longer tentacles than it was told about
can draw more than the limit. With 4 × 12 the dim modes are never touched; the bright ones at full
brightness keep roughly 40 to 90 % of the slider, the ambient modes and the loud sound modes the
least. At half brightness only those are dimmed, and at the default 20 % nothing.
`power_sim` shows the factor per mode in its last column. A jelly whose LEDs are fed straight from
the supply can turn the limit off with `-DJELL_CURRENT_LIMIT_MA=0`.

## Getting started

### Quick start: the current firmware onto a jelly

For anyone who just wants the jelly to run. You need the jelly, a computer, and a USB cable that carries
data (some are charge-only). Nothing has to be installed.

1. Open the [latest release](https://github.com/MacBachi/Jellyfish/releases/latest) and download the
   file called `JellyFloatOS-v….uf2`. Skip the one with `ring39` in its name; that is for one particular
   jelly with a 39-LED ring.
2. Unplug the jelly. Hold the small BOOTSEL button on the Pico, plug the USB cable into the computer
   while holding it, then let go. A drive named `RP2350` appears. If it does not, the cable is charge-only
   or the button was not held.
3. Copy the `.uf2` file onto that drive. The drive vanishes by itself a moment later: the jelly now runs
   the new firmware. The jelly keeps only two small things in flash across updates: its Find My key, if
   set up, and the bloom's last look (mode, brightness, hue, cycle, filament switch, sensitivity) plus its
   own microphone trim, so nothing needs migrating.
4. Plug the jelly into its USB power supply. The Pico's onboard LED blinks fast while it looks for a jelly
   network and goes solid after up to two minutes: this jelly now runs the network. Switch on further
   jellies after that; they blink slowly once they have joined.
5. On your phone, join the WLAN called 🪼 with the password `FroschUndMaus` and open **http://192.168.4.1**.
   The page shows the jelly and lets you pick modes, brightness and colour.

### Build it yourself

You need CMake, Ninja, the ARM GNU toolchain and the Pico SDK 2.x **with submodules** (they hold the WLAN
driver and lwIP):

```bash
brew install cmake ninja && brew install --cask gcc-arm-embedded
git clone -b 2.2.0 --recurse-submodules https://github.com/raspberrypi/pico-sdk ~/pico-sdk
```

Then, from the repository root:

```bash
cp .github/pico_sdk_import.cmake firmware_cpp/
PICO_SDK_PATH=~/pico-sdk cmake -S firmware_cpp -B firmware_cpp/build -G Ninja -DPICO_BOARD=pico2_w -DCMAKE_BUILD_TYPE=Release
cmake --build firmware_cpp/build
```

The firmware is `firmware_cpp/build/JellyFloatOS.uf2`. The CI does the same on every push and attaches the
result as an artifact; a pushed tag such as `v1.0.0` publishes it as a release, with the
default firmware and the 39-LED GRB/RGB variant attached. `python3 firmware_cpp/tools/elf_size.py
firmware_cpp/build/JellyFloatOS.elf` prints how much flash and RAM a build takes; the CI puts the same
numbers in its job summary. `make -C firmware_cpp/tools/power_sim run` builds the effect code for the
host and prints the supply current of every mode, see "Power" above.

### Versions

The `VERSION` file at the repository root is the one version number for firmware and app: CMake compiles
it into the firmware, and the app's build stamps it into its Info.plist. Between releases it reads like
`1.0.1-dev`; a release sets it to the plain number and pushes the matching tag (the release job refuses a
tag that does not match). Every jelly announces its version and its number of modes in its `HELLO`, prints
them on the serial console at boot, and the app shows what each jelly runs, what the newest version is and
where they differ.

Mixed versions keep working. Nothing is refused: a jelly told a mode number it does not know wraps around
to a lower one (mode 19 on a 19-mode jelly shows mode 0), and the app says so on the tile and in the
Jellies tab instead of hiding the mode.

Ring size, colour order of the strips, network name and password can be set per build without editing
the sources:

```bash
cmake ... -DJELL_RING_LEDS=39 -DJELL_RING_ORDER=RBG -DJELL_TENTACLE_ORDER=GRB -DJELL_WIFI_SSID=bloom -DJELL_WIFI_PASSWORD=secret123
```

Find the colour order with the LED channel test mode: it must show red, then green, then blue.

The same three options are inputs of the CI workflow's manual run ("Run workflow" in the Actions tab), which
attaches the variant as an artifact, e.g. `JellyFloatOS-ring39`. The ring size matters: it sets the angular
spacing of the ring's pixels, so a 39-LED ring built with the default 96 would show position-based effects
squeezed into part of the circle.

## The bloom: WLAN between jellies

Every jelly runs the same firmware. On power-up it listens for the jelly network for a random 10 to 120
seconds. If it hears one it joins as a station; if not, it listens through one more scan and then becomes
the access point itself. So: switch the first jelly on, wait for its onboard LED to go solid, then switch
on the rest. If the AP jelly falls silent for 6 seconds, the others keep their last state, look for it
for 60 to 80 seconds (long enough for a reboot, with a random spread so they do not all become APs at
once), and only then hold a new election. A hardware watchdog restarts a jelly whose network or LEDs
have stopped; the boot banner says so.

- Network name is the jellyfish emoji 🪼, password `FroschUndMaus`. Both can be changed at build time, see above.
- Joining the network is the only access control. Anyone on it can control the bloom.
- Onboard LED: fast blink = looking for a network, solid = access point, slow blink = station.
- Jellies with different firmware versions can share a bloom; modes travel as bare numbers, so a mode a
  jelly does not have wraps to a lower one there. Each jelly announces its version, see "Versions" above.

### Commands

Control is one plain-text line per UDP datagram on port 4210. From a laptop on the jelly network:

```
nc -u 192.168.4.1 4210          # then type commands, one per line
nc -lu 4210                     # in a second terminal: watch heartbeats, beats and replies
```

| Command | Effect |
|---|---|
| `MODE n`, `NEXT`, `PREV` | switch the display mode on every jelly |
| `BRIGHT 0..1` | overall brightness of the strips |
| `NOODLE 0\|1` | whether that brightness also dims the four filament LEDs. Off by default: they stay at full output while the strips are turned down. |
| `HUE deg` | shift every colour by this many degrees |
| `CYCLE s` | period of the palette cycle mode |
| `IDENT` | the AP jelly blinks red three times, all others blue |
| `BLINK <id>` | only that jelly blinks (red if it runs the network, blue otherwise). Send it to any jelly; the AP announces it as `IDENT <start> <id>`. |
| `HELLO` | roll call: every jelly answers `HELLO <id> <AP\|STA> <slot> <ip> <version> <modes>` |
| `SENS <0.1..3>` | sound sensitivity for the whole bloom, like `BRIGHT`: a gain on every microphone-driven value. Carried in STATE. |
| `TRIM <id> <0.25..4>` | one jelly's own correction on top of `SENS`, for a microphone that hears louder or softer than the others. The jelly keeps it in flash. |
| `TENTACLES <id> <0..7> <0..16>` | how many tentacles hang on one jelly and how many LEDs each has, for its current limit (default 4 × 12). All headers are driven either way. The jelly keeps it in flash. |
| `TEMPO <period_us> <anchor_us> <conf>` | sent by the AP with every STATE: the tempo its microphone hears, as beat period, the master time of one beat and a confidence 0..1. Stations run Pulse and the other tempo-driven modes on it, so the bloom breathes together and a jelly that joins is in step at once. |
| `BEAT [<n>]` | a beat. The AP sends one for every beat its microphone hears, numbered with its running count, so all jellies agree on which beat this is (Relay walks on it) and a lost packet heals with the next. Send a bare `BEAT` to the AP to trigger one by hand. |
| `HELLO <id> <role> <slot> <ip> [<version> <modes> [<level> <floor> <ceil> <trim> <tentacles> <leds>]]` | who is here. Jellies send one every 10 s; since 1.2.0 they add the microphone's calibration and the tentacles they count, which the roster on the web page shows. |
| `HELLO <id> APP <slot> <ip> [<version> <modes>]` | register as an app: get a colour slot and unicast copies of everything the AP sends (STATE, BEAT, IDENT, SLOT) plus a `LEVEL 0..1` microphone stream, for 15 s per HELLO. The AP answers with its own `HELLO` and one for every jelly it has heard from lately, and passes later jelly `HELLO`s on, so the app has the whole roster. Phones need this because iOS does not let apps receive broadcasts. |

The USB serial console prints the election, role changes, every command sent or received, and the time
offset a station keeps to the AP's clock.

### Modes

In button order; the number is what `MODE n` takes.

| n | Mode | What it does |
|---|---|---|
| 0 | Breathe | a 6 s pulse from the ring down the tentacles |
| 1 | Glimmer | near dark, sparse cyan/green sparks |
| 2 | Aurora | slow bands of green, teal and violet |
| 3 | Current | a gentle wave travelling up the tentacles |
| 4 | Lantern | warm amber with a hint of candle flicker |
| 5 | Moonlight | very dim, cool blue-white night light |
| 6 | Drizzle | single slow drops with trails |
| 7 | Fireflies | single LEDs glowing up and down in yellow-green |
| 8 | Swarm | a pulse that visits one jelly after the other, in each jelly's palette colour |
| 9 | Whisper | slow microphone response, cool when quiet, warm when lively |
| 10 | Playlist | cycles through the calm modes every 3 minutes, all jellies together |
| 11 | Mic field (default) | the original sound-reactive noise field |
| 12 | Drops | beat-triggered drops down the tentacles |
| 13 | Sundown | a sunset over the ring: the sun swells with the bass, the sky drifts with the pads, the hats spark on the water |
| 14 | Tide | the last two seconds of the bass wash down the tentacles while the ring breathes with the pads |
| 15 | Pulse | breathes on the beat the tempo tracker locked onto, colour from the melody band |
| 16 | Rise | follows the arc of a track: cool to gold while it builds, a bloom when the bass returns |
| 17 | Voice | a bright spot travels the ring with the lead line, colour and height from the melody band |
| 18 | Relay 1/4 | every beat hands the pulse to the next jelly, in colour-slot order |
| 19 | Palette | one colour per jelly |
| 20 | Palette cycle | same, rotating one colour further every `CYCLE` seconds |
| 21 | Ambient rainbow | |
| 22 | Ambient deep sea | |
| 23 | Mic level check | prints levels to the serial console |
| 24 | LED channel test | red, green, blue, and one noodle at a time |
| 25 | SOS | the whole jelly flashes SOS in red Morse code, all jellies in step |
| 26 | Relay 4/4 | like Relay 1/4, but the pulse moves on once per bar (every fourth beat) and lingers, so the walk around the room is easy to follow |

## The web page

Every jelly serves a control page on port 80; the one that runs the network is at
**http://192.168.4.1** once your phone or laptop has joined the 🪼 network. The page shows the jelly
itself: the colours on its ring, tentacles and noodles as they are right now, drawn as a jellyfish, and
under it the mode tiles, brightness, colour shift and cycle, Identify and roll call, the roster with
every jelly's firmware version, and which modes a jelly with older firmware lacks. Nothing needs to be
installed, and the page never changes anything persistent: it only sends the runtime commands above.

How it works (`firmware_cpp/jell_web.cpp`, `firmware_cpp/web/`): lwIP's httpd serves `index.html` from
flash, `GET /api/state.json` returns this jelly and its roster, `GET /api/frame.bin` the current LED
colours (R, G, B per ring LED, then per tentacle LED, then one byte per noodle), and `POST /api/cmd`
takes one command line, handled exactly like a line from the network; `POST /api/findmy` takes the Find My public key, see below. The page polls the frame about
twelve times a second and the state once a second over a kept-alive connection. Everything under
`firmware_cpp/web/` is compiled into the firmware at build time, so a page change is a firmware build.

## Updates over the air

From 1.2.0 a jelly can take new firmware over the jelly network, from the JellyFloat app. Once per
jelly it needs one last update over USB, which installs a partition table with two program
partitions, A and B:

    tools/ota/ota_prepare.sh JellyFloatOS-v1.2.0-ring94-GRB-tRGB.uf2

(the `.uf2` for that jelly's variant; it keeps the Find My key and the remembered settings). The
console then says `ota: running from partition 0`.

**In the app**, the Jellies tab: "Download the newest firmware" while the phone has internet, then
on the jelly network "Update to …" next to each jelly. The app sends the image in 4 KB pieces; the
jelly writes them into the partition it is not running from and keeps playing. Only when the image
is complete and its signature matches does it restart into it, on trial: the new firmware confirms
itself once its LEDs and radio run, and the old partition is retired. If it never gets that far,
the watchdog restarts the jelly and the bootrom falls back to the old firmware. A broken
connection during the transfer changes nothing; the next attempt resumes where it stopped.

**Signatures.** Release images are signed with an ECDSA P-256 key that lives only on the
maintainer's Mac (`~/.jellyfloat/ota-signing-key.pem`); the firmware carries the public half
(`firmware_cpp/ota/ota_pubkey.h`) and refuses anything else. The CI publishes the `.bin` files with
each release; `tools/ota/release_sign.sh v1.2.0` signs them and attaches the `.sig` files.

**Protocol**, for scripts: `GET /api/ota.json` (capable, running and target partition, state,
bytes written), `POST /api/ota/begin` with `<size> <signature as 128 hex digits>`, `POST
/api/ota/chunk` with a 4-byte little-endian offset followed by up to 4096 bytes, in order, and
`POST /api/ota/finish`.

## Find My

Every jelly can be a tag in Apple's Find My network, the way [OpenHaystack](https://github.com/seemoo-lab/openhaystack)
does it: it advertises over Bluetooth LE with a P-224 public key, passing iPhones report its position to
Apple, and whoever holds the private key can decrypt the reports with OpenHaystack, macless-haystack or
FindMy.py. The private key never reaches the jelly, and the jelly's key can be set exactly once.

**Setting it up**

1. Open `tools/findmy/keys.html` from the repository in a browser (a local file is fine; it needs no server
   and no internet). "Generate" makes a key pair in the browser with `crypto.getRandomValues`, in the
   OpenHaystack format. Copy the private key into your Find My tool and keep it safe.
2. Switch the jelly on and press either of its buttons within 60 seconds. That opens the provisioning
   window for ten minutes; without the press the jelly refuses every key, so nobody else on the jelly
   network can plant one.
3. On the jelly's page (http://192.168.4.1), the Find My card now takes the public key. Paste it and
   send it. The jelly writes it to flash and starts advertising within a second or two; the card says
   "advertising for Find My".

4. Reading the reports needs an Apple ID (a spare one; Apple sometimes locks accounts that use this
   private API) and a way to look like an Apple device. `tools/findmy/locate.py` does that with
   [FindMy.py](https://github.com/malmeloo/FindMy.py) on the Mac: no server, no Docker, the `anisette`
   library imitates the device inside the process. First run: `python3 -m venv venv && venv/bin/pip
   install findmy`, then `venv/bin/python -W ignore locate.py --keys keys.json`; it asks for the Apple
   ID, the password and the second-factor code once and keeps the session in `account.json`. It prints
   every report of the last week and an Apple Maps link for the latest. Verified end to end on jelly
   0451 on 4 September 2026: key set from the phone, first reports three minutes later.

OpenHaystack's own macOS app needs a Mail plugin that current macOS no longer loads, and the mobile
clients need a server; the script is the lightest way that still works.

That is final: the sector is locked and further keys are refused, with or without a button press. The
card's other button, "Permanently disable Find My", writes a sentinel instead of a key and locks just the
same, for jellies that should never be findable. Only the factory-reset image undoes either:
`JellyFloatReset.uf2` from the release, flashed like the firmware, erases the key sector and the sector
with the remembered look and trim (the onboard LED blinks three times slowly when it is done), after which
the normal firmware goes back on and setup starts over. It is a separate file on purpose and never part of
a firmware update.

**How it works.** `firmware_cpp/jell_findmy.cpp` keeps a 40-byte record (magic, state, key, checksum)
in the fourth flash sector from the end, outside the program image, which the linker script keeps clear
of the last four sectors (BTstack's own storage sits in two of them). Firmware updates do not touch it.
At boot the record decides: erased means not set up and no advertising; a key means advertise in the
OpenHaystack layout (the address is the key's first six bytes with the top bits set, the payload bytes
6 to 27, one to two seconds apart, non-connectable) through BTstack on the same CYW43 chip that does the
WLAN; the sentinel means skip Bluetooth entirely. Writes come in through `POST /api/findmy` on the web
page, are validated there and performed by the main loop with the other core paused. `state.json` carries
the state and the window, `tools/findmy/test_keys.py` checks the browser-side maths against the Python
`cryptography` library that the OpenHaystack scripts use.

## The app: JellyFloat for iPhone

The same controls as the web page, plus the phone as a jelly of its own: a virtual jellyfish on screen
runs the same effects on the shared clock, and the Jellies tab shows every jelly with its firmware
version. The app joins the 🪼 network through iOS' own dialog and speaks the UDP protocol above; it
registers with `HELLO <id> APP` and gets unicast copies of everything, so it needs no multicast
entitlement. English and German. A demo bloom inside the app shows everything without hardware.

Build: `cd ios && xcodegen generate && open JellyFloat.xcodeproj` (Xcode 16 or newer, `brew install
xcodegen`; put your Team ID into `ios/Local.xcconfig` for device builds). `ios/scripts/install-device.sh`
puts a development build straight onto the iPhone plugged into the Mac; `ios/scripts/archive.sh`
archives and uploads to App Store Connect. `ios/AppStore/SUBMISSION.md` walks through every field of
the App Store listing, with the texts in both languages under `ios/AppStore/metadata/` and the notes
for App Review; `PRIVACY.md` is the privacy policy the listing links to. The app collects nothing and
never connects to the internet.

## The power board

Optional, for a bloom that hangs where its plugs are hard to reach: an ESP32 board with eight relays
switches the USB supply of each jelly. It opens its own network `⚡️` and serves a page in the look of
the jellies' page at <http://192.168.5.1>: tap a port to switch it, **Restart** to take a jelly's power
away for three seconds, names for the ports. After power-up the ports come on one after another, two
seconds apart, so the jellies do not all pull their inrush current at once. Wiring, build and the API
are in [`powerboard/README.md`](powerboard/README.md).

## Repository layout

| Path | Content |
|---|---|
| `firmware_cpp/` | the firmware: `JellyFloatOS.cpp` (main, both cores), `jell_net` (WLAN, election, protocol), `jell_web` + `web/` (the web page), `jell_effects` (modes), `jell_canvas` / `jell_led` (frame buffer, WS2812 output, crossfade), `jell_audio` (I2S microphone), `jell_state` (core-to-core state), `jell_config.hpp` (everything tunable), `jell_findmy` (Find My), `reset/` (the factory-reset image), `tools/elf_size.py` (flash and RAM report), `tools/power_sim/` (supply current per mode) |
| `tools/findmy/` | Find My: the key generator page (plain JavaScript P-224), its cross-check against Python, and `locate.py` to read the reports |
| `powerboard/` | the power board: ESP32 firmware (PlatformIO), its web page, and a mock of the board for working on the page |
| `pcb/` | KiCad project and JLCPCB production files for the Jellyboard |
| `3D print files/` | base, ribs, pillar, loops, fabric plug |
| `ios/` | the JellyFloat iPhone app (SwiftUI, English and German); `AppStore/` holds the listing texts, screenshots and the submission guide |
| `PRIVACY.md` | privacy policy for the app, German and English |
| `VERSION` | the one version number for firmware and app |
| `.github/workflows/` | CI: build on every push, release on `v*` tags |

## Roadmap

- Hardware test of the WLAN sync and the calm modes on a real bloom, tuning of beat thresholds and brightness floors.
- A software current limit for USB-powered builds.
- More tentacles per jelly and re-election details for larger blooms.

## License

MIT, see [LICENSE.md](LICENSE.md). The original project is MIT as well; its copyright notice is kept.

## Acknowledgments

- Alex and the Sheffield-by-the-Sea crew for the jellyfish, the board and the original firmware.
- [Pimoroni](https://shop.pimoroni.com) for parts and the write-up.
- The Raspberry Pi Pico SDK team; `firmware_cpp/dhcpserver.c` is from pico-examples (BSD-3).
