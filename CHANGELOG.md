# Changelog

All notable changes to JellyFloatOS. The project continues the Sheffield-by-the-Sea Jellyfish firmware;
entries start where the fork diverged.

## 1.2.0 - 2026-11-29

### Added
- A current limit of 1.5 A for the whole jelly (`JELL_CURRENT_LIMIT_MA`, 0 turns it off). The
  bright modes at full brightness drew 2 to 4 A through the micro-USB socket and its single
  0.4 mm trace, enough to brown the jelly out (Identify at full brightness did). Every frame
  the firmware estimates the current from the colours it sends, with cautious LED figures, and
  scales the frame down evenly when it would be over. An estimate, not a measurement: the
  board has no current sensor. `power_sim` shows the factor per mode.
- Each jelly knows how many tentacles hang on it and how many LEDs each has (`TENTACLES <id>
  <count> <leds>`, −/+ next to each jelly in the roster, kept in its flash; 4 × 12 until told
  otherwise). The current limit counts only those LEDs, of the tentacles the brightest ones,
  so it does not matter which headers they hang on. All seven headers are still driven.
- Updates over the air, from the app. One last USB update per jelly installs two program
  partitions (`tools/ota/ota_prepare.sh`); after that the app downloads signed firmware from the
  newest release and sends it to each jelly, which writes it into its spare partition, checks the
  ECDSA signature and restarts into it on trial, falling back to the old firmware if the new one
  does not come up. An interrupted transfer changes nothing and resumes. Releases carry the
  94-LED variant and `.bin` files now; `tools/ota/release_sign.sh` signs them.
- Blink a single jelly: `BLINK <id>`, a button next to each jelly in the roster of the web
  page and the app. Only that jelly blinks; the rest keep playing.
- Mode 26, Relay 4/4: the pulse walks from jelly to jelly once per bar instead of on every beat
  and lingers on each jelly, so the walk is easy to follow. The beat-by-beat Relay is now
  called Relay 1/4; its number stays 18.
- Sound sensitivity for the whole bloom (`SENS`, a slider on the web page) and a trim per jelly
  (`TRIM <id> <factor>`, −/+ next to each jelly in the roster), for microphones that hear louder
  or softer than the others. Every jelly announces how loud it hears and its own floor and
  ceiling in its hello, and the roster shows them, so you can see whether the jellies agree.
- The AP shares the tempo it hears (`TEMPO` line, once a second: beat period, the master
  time of a beat, confidence). Stations run Pulse and every other tempo-driven mode on it
  instead of their own guess, so the bloom breathes together and a jelly that joins or
  rejoins is in step at once. After the AP falls silent the shared tempo keeps running
  for a while and fades, and the jelly's own tracker takes over.
- Every jelly remembers the bloom's look in flash: mode, brightness, hue, cycle, filament switch
  and sound sensitivity, plus its own microphone trim. A jelly that restarts and ends up as the
  AP brings the look back instead of waking up bright in the default mode. Written only after
  the values have stopped changing for 10 s and at most once a minute; the factory-reset image
  erases it along with the Find My key.
- A hardware watchdog. Core 0 feeds it from the main loop, and only while core 1 keeps
  rendering, so a jelly whose network stack or LED loop has stopped restarts itself within
  8 s instead of hanging bright and frozen until someone pulls the plug. The boot banner
  reports a watchdog restart and why.
- The power board (`powerboard/`): firmware for an ESP32 board with eight relays that switches the
  USB supply of each jelly. Own network `⚡️`, a page in the look of the jellies' page with a switch,
  a restart and a name per port, and a staggered start after power-up: one port every two seconds.

### Changed
- The microphone's DC offset is followed slowly across buffers instead of being subtracted
  per 7 ms buffer. That subtraction worked as a high-pass at 143 Hz: it took most of a
  50-60 Hz kick away from the bass band and added a 143 Hz sawtooth to it. Beats on the kick
  should come through clearer; check the sound modes by ear.
- The LED strings are fed in turn, one LED each, instead of one string after another: a frame
  takes as long as the ring alone (about 2.9 ms) instead of all strings together (about
  5.3 ms of a 7 ms frame on a 94-LED jelly), which left almost no room before audio buffers
  were lost. Per-pixel hue wrapping and two double-precision constants in the default and
  ambient modes no longer go through library calls.
- How loud a sound counts is now measured against each jelly's own recent range: a floor that
  follows the quiet moments and a ceiling that follows the loud ones, both over about a
  minute. The old fixed clamps made the level depend on the sound pressure at the microphone,
  so the jelly nearest the speaker reacted most and the far ones hardly at all. A silent room
  still stays dark.

### Fixed
- Updates over the air: a transfer that failed (a bad signature, a broken connection, a new
  begin) left a complete image without the trial flag in the spare partition, which the
  bootrom could have started on a later power-up, unsigned and with no way back. The image's
  first sector now stays in RAM until the signature checks out and is only then written,
  marked for a trial run; the start of the spare partition is erased when an update begins
  and whenever one fails. No update starts while the last one is still unconfirmed, so the
  image a trial run falls back to is never touched. Confirming a trial run happens with
  core 1 locked out of flash.
- The web server took memory with malloc inside lwIP's interrupt. If that landed while the
  main loop was inside malloc (a signature check does so constantly), core 0 hung and the
  watchdog restarted the jelly. Answers now come from fixed buffers; when all are busy the
  jelly answers 503 instead of a misleading 404.
- An upload cut off mid-body was taken for a whole chunk, after which every further chunk
  was refused until a restart; a reset connection kept the upload slot taken for good. Only
  complete bodies count now (for commands too), and stale slots are freed.
- `nan` and `inf` in a command (BRIGHT, HUE, CYCLE, SENS, TRIM, TEMPO, a HELLO) got past every
  range check, spread through STATE to the whole bloom, broke the status JSON of every jelly
  and could leave the sound modes stuck until a restart. Such numbers are refused now, and a
  station clamps the AP's STATE like its own commands.
- Writing the Find My key could cut an LED push short; every flash write now waits for core 1
  to finish its frame. The tempo console line could show an age of years.
- A jelly alone could stay in the election for good, fast-blinking and never becoming the
  AP, when the chip never finished the scan running at the end of the waiting time. A scan
  that did not start no longer counts as the last listen either, and is retried after a
  pause instead of on every loop.
- The AP handed out only 8 addresses, each for 24 h: a bloom of six with three phones used
  them all, and the next jelly kept joining without ever getting an address. Now 24
  addresses with a 2 h lease. The DHCP server's sockets are opened and closed under the lwIP
  lock, and it reads options only from a zeroed buffer.
- Two more console prints ran inside lwIP's interrupt (a phone getting an address, an update
  starting or being refused), the kind of print that hung a station in 1.0. They are logged
  from the main loop now.
- An AP short of network buffers (stalled browser connections) took that for a dead
  interface, restarted it and dropped the whole bloom. Only real send errors count now.
- A HELLO with an id of 5 to 7 characters never matched its own roster entry, so every hello
  took a new colour slot until the roster was full. Words too long for their field are
  refused instead of cut, and roster fields (id, version, address) may hold only plain
  characters, so nothing in them can turn into markup on the web page.
- After an update was confirmed, a failed erase of the old partition went unnoticed and the
  jelly could come back on the old firmware after a power cycle; it is retried until it
  works. An update started in the instant between the last chunk and its check is refused
  instead of accepted and then failed.
- A station's clock now follows the AP's from the least delayed of its last 16 STATE lines,
  like the app; before, every 50 ms of Wi-Fi delay made it jump and jump back.
- The animation clock lost precision as the AP's uptime grew: after a day and a half the
  fast flicker moved in 15 ms steps, after twelve days the whole jelly ran at about 8 frames
  a second. It wraps every 4.5 h now, on every jelly at the same moment, behind a crossfade.
- Hues below 0 (a negative hue shift) came out in the wrong colour.
- The mic level check mode printed a line per frame and could stall the LEDs when the
  terminal did not keep up; it prints about 9 a second now.
- App: hardening and stability.
  - A garbled or hostile line from the network (a NaN, infinity, a huge number, a broken
    address) could crash the app on every phone at once; every number is now checked and
    clamped, and addresses must be plain IPv4.
  - After the AP restarted, the app stopped receiving until it had been in the background. A
    silent link now gets a fresh socket every 5 s, "Looking for the bloom" gives up after 10 s
    with a reason, and a refused local-network permission says so.
  - Coming back from a short trip to the background (under 12 s, or with "stay on the jelly
    network" on) reconnects without asking again.
  - The "join automatically?" question after "Not now" could be swallowed while the join sheet
    slid away, which blocked joining until the app restarted. Swiping the sheet away now
    counts as "Not now".
  - The jelly list drops jellies gone for 45 s, and a row of the former AP no longer points at
    the new AP's address (its update button could have hit the wrong jelly).
  - Updates over the air: a jelly out of reach for a moment is no longer marked "needs USB";
    a second tap no longer starts a second transfer; the screen stays on during a transfer;
    an update only resumes the very image it started with; the app checks it talks to the
    right jelly; a restart that raced the last poll no longer reads as a failure, and the app
    waits until the jelly runs the new firmware and has confirmed it.
  - The phone's clock follows the AP's from the least delayed of the last 16 STATE lines,
    instead of jumping on every 50 ms of Wi-Fi delay; the virtual jelly no longer stutters.
  - The sensitivity slider is hidden while the AP runs firmware without SENS (it snapped back
    to ×1.00 every second), the filament switch reads "off" from old firmware like the
    firmware itself, and a remembered password survives a launch before the first unlock.
  - The virtual jelly draws its glow with gradients instead of a blur per LED, and changes the
    interface does not show no longer redraw every screen ten times a second.
- Relay never pulsed on the AP or on a jelly on its own, and stations disagreed about whose
  turn it was: each counted the beats it happened to receive since boot. The AP now numbers
  its beats (`BEAT <n>`) and carries the count in STATE, every jelly adopts it, and a jelly
  counts its own microphone's beats whenever it is not following an AP. Entering Relay no
  longer fires a pulse on the count it finds.
- Stations that lost the same AP all became APs at the same moment: the 60 s rejoin wait had
  no spread. It is now 60 to 80 s at random, so one of them wins and the others join it.
- A join that failed restarted the election from scratch, so a network that kept refusing
  us could keep a jelly scanning for good. The election now carries on where it was; after
  three failed joins in a row the jelly holds a normal election instead. The chip is told to
  leave the network on every failure path, which a scan while still associated needs.
- The AP checks its own interface every 5 s: when broadcasts keep failing or the link is
  reported down it restarts the interface, and if that does not help it reboots. The AP's
  rival scan is off by default (an AP-mode scan cannot see networks with its own name).
- The roster never freed a slot, so a phone reconnecting under new ids could fill it and
  leave a jelly without a colour slot for good. A member silent for 35 s now hands its slot
  to a newcomer. Datagrams dropped because the receive queue was full are counted and logged.
- A ring sometimes showed the new picture only up to some LED and the old one beyond it,
  mostly on a mode change. Each pixel was computed between two pushes to the PIO, which left
  gaps on the data line; a strip whose reset threshold is short latched in such a gap. The
  frame is now computed first and pushed back to back.
- A station dropped off the network one second after joining. The AP-silence watchdog compared
  a timestamp taken at the top of the poll with one stamped while handling the STATE line in
  the same poll; the difference wrapped and looked like two weeks of silence. Only a stamp that
  is genuinely older counts now.
- A station that lost its AP started scanning while still associated, and the chip never
  reported such a scan as finished: the jelly sat in its "last listen" for good and neither
  rejoined nor became an AP. It leaves the network before scanning, and a scan that has not
  finished after 20 s is abandoned.

### Fixed
- A station that loses its AP now looks for it for a fixed 60 s before holding an election of
  its own. The random 10 to 120 s election right after an AP restart was how two jellies ended
  up as two networks with the same name.

### Fixed
- Two jellies powered while apart each became an access point and stayed two networks with
  the same name for good: an AP never scanned again. It now looks every 30 s; if a second
  jelly network is on air, the AP whose MAC compares lower steps down and joins the other.

### Fixed
- A station could lose its USB console and, with it, the ability to be reflashed or heard,
  while its LEDs kept running: the WLAN scan callback printed from the driver's interrupt
  context, and the USB stack it went through is not re-entrant. Nothing prints from driver,
  lwIP or BTstack callbacks any more; sightings are recorded there and logged from the main loop.

### Fixed
- Identify no longer lights every LED at full brightness whatever the brightness was set to.
  A 94-LED ring on one full channel pulls around 2 A through the micro-USB socket and the
  board's single 0.4 mm trace, which can drop the rail far enough to reset the jelly. It now
  blinks at 30 %, or at the current brightness if that is already higher.

### Added
- Six sound-reactive modes built on a proper analysis of the microphone. The signal is split
  into bass, mid, melody and treble by a filter bank whose state carries across the 7 ms
  buffers, and from those come a build-up measure, a silence measure and a tempo tracker that
  locks a phase onto the bass onsets. Sundown and Tide follow the bands; Pulse breathes on the
  tracked beat; Rise follows the arc of a track and blooms on the drop; Voice puts the lead
  line on the ring; Relay hands the pulse from jelly to jelly on the bloom's shared beat.
  All of them ease into a resting picture when the room falls silent.
- The apps get the whole analysis in the `LEVEL` stream and render the same six modes.

### Added
- The brightness setting no longer dims the four filament LEDs: they stay at full output while the
  strips are turned down, which is what the jelly's glow wants. A switch on the web page ("Brightness
  dims the filaments too") puts them back under the slider, and the new `NOODLE 0|1` command carries
  the choice through the bloom. The app has the same switch, and its virtual jelly follows it.

### Added
- The brightness setting no longer dims the four filament LEDs: they stay at full output while the
  strips are turned down, which is what the jelly's glow wants. A switch on the web page ("Brightness
  dims the filaments too") puts them back under the slider, and the new `NOODLE 0|1` command carries
  the choice through the bloom.

### Fixed
- The app declares all four interface orientations. App Store Connect refuses a build that names
  only portrait (error 90474).

## 1.1.0 - 2026-09-04

Find My verified end to end on jelly 0451: key from the browser, set from the phone, reports fetched
three minutes later. Reading the reports has a script now.

### Changed
- Jellies start at 20 % brightness instead of 100 %; the page and the app assume the same until the
  jelly reports.

### Added
- The roster, on the web page and in the app's Jellies tab, shows each jelly's address as a link to that
  jelly's own web page.
- `tools/findmy/locate.py`: fetches and prints the Find My reports for a key with FindMy.py, no server.

## 1.0.0 - 2026-09-04

First stable release: firmware and iPhone app under one version number, the app prepared for the
App Store, the project on its own (the GitHub fork relation to the original repository is being cut).

### Added
- Find My: every jelly can be an OpenHaystack tag. `tools/findmy/keys.html` makes the P-224 key pair in
  the browser; a button press within 60 s after boot opens a ten-minute provisioning window; the web page
  writes the public key (or a "never" sentinel) once into a reserved flash sector that updates leave
  alone; the jelly then advertises over BLE through BTstack. `JellyFloatReset.uf2`, a separate image on
  every release, erases the sector. The linker script keeps the program out of the last four sectors.
- `firmware_cpp/tools/power_sim`: builds the effect code for the host and prints the supply current of
  every mode for three measured WS2812B models.
- The iPhone app speaks German as well as English (string catalogues in `ios/JellyFloat/Resources/`).
- The join prompt offers the demo bloom to people without hardware, and to App Review.
- App Store material: `ios/AppStore/` with the listing texts in both languages, screenshots, the
  submission guide and the reviewer notes; `PRIVACY.md`; `ios/scripts/archive.sh` archives and uploads.

### Changed
- The app's `CFBundleShortVersionString` is the numeric part of `VERSION` (App Store Connect rejects
  `1.0.1-dev`); the full string moves to `JellyVersion`, which the app shows and compares.
- The release job tolerates a second CI run for the same tag and refreshes the files instead of failing.
- The iPhone app is developed again, alongside the web page; 0.9.0 had set it aside.

### Removed
- The release tags inherited from the original repository (`v1.0.0` to `v1.0.5`, `V1.0`, `1.0.1`) belong to that project and are dropped here; locally they live on as `upstream/<tag>`. For the record: 1.0.1=fbf8cde, V1.0=c9277e3, v1.0.0=fbf8cde, v1.0.2=384fc7f, v1.0.3=f8b9598, v1.0.4=7e49f25, v1.0.5=d2adb6b.
- README: the power notes now rest on the KiCad file, measured LED currents and the simulation; the
  calm modes peak at 1 to 2.6 A at full brightness, not "2–15 %". A quick-start section for putting
  the current release onto a jelly without installing anything.

## 0.9.0 - 2026-09-04

The web page replaces the iPhone app; verified on jelly 0451.

### Added
- A web page on every jelly (port 80, `http://192.168.4.1` on the one that runs the network): the
  jelly's own LEDs drawn live as a jellyfish, mode tiles, brightness, colour shift and cycle, Identify,
  roll call, the roster with firmware versions and missing modes. It only sends runtime commands.
  `GET /api/state.json`, `GET /api/frame.bin` and `POST /api/cmd` behind it.
- `firmware_cpp/tools/elf_size.py` reports flash and RAM use; the CI adds it to the job summary.

### Changed
- lwIP gets a little more room (8 KB heap, 16 packet buffers, 8 TCP connections) for the page.
- The iPhone app in `ios/` is superseded by the web page and no longer developed.

## 0.5.0 - 2026-09-03

First release with the JellyFloat iPhone app and the shared version number.

### Added
- Per-build options `JELL_RING_LEDS`, `JELL_RING_ORDER`, `JELL_TENTACLE_ORDER`, `JELL_WIFI_SSID`,
  `JELL_WIFI_PASSWORD` as CMake variables and as inputs of the CI workflow's manual run, so one source
  tree serves rings of any size and strips of any colour order.
- Colour orders RBG, BRG and BGR in the LED driver.
- Releases carry two firmware files: the default ring and the 39-LED GRB ring with RGB tentacles.
- One version number for firmware and app, kept in `VERSION`. The firmware compiles it in, prints it at
  boot and announces it with its mode count in every `HELLO`; the app stamps it into its build.
- The app shows each jelly's firmware version against the newest it knows, flags modes that not every
  jelly has (on the tile and under the mode name), and says which mode an older jelly shows instead.
  Mixed versions keep working; nothing is refused.
- The AP answers an app's `HELLO` with the whole roster and passes jelly `HELLO`s on to apps; stations
  say hello every 30 s so the roster stays fresh.
- SOS mode: red Morse "SOS" on the shared clock (mode 19).
- JellyFloat iOS app in `ios/`: mode tiles, brightness/hue/cycle, roll call and identify, Wi-Fi
  joining with remembered network, and the phone as a virtual jelly rendering the same effects.
- App subscribers: `HELLO <id> APP ...` registers a phone for unicast copies of every line the AP
  sends, plus a `LEVEL` microphone stream, so iOS apps work without the multicast entitlement.

## 0.1.0 - 2026-09-02

First release under the JellyFloatOS name.

### Added
- WLAN between jellies: automatic access point election (random 10–120 s listen, final scan, then AP),
  DHCP server on the AP, re-election when the AP disappears.
- UDP text protocol on port 4210: `MODE`, `NEXT`, `PREV`, `BRIGHT`, `HUE`, `CYCLE`, `BEAT`, `IDENT`,
  `HELLO`, `SLOT`, `STATE` heartbeat with the AP's clock for time sync.
- Sync of mode, brightness, hue offset, cycle period, animation clock and beats across the bloom;
  buttons on any jelly act on all.
- Identify command: the AP blinks red three times, all others blue, in step.
- Colour slots per jelly and the modes Palette and Palette cycle.
- Ten calm modes: Breathe, Glimmer, Aurora, Current, Lantern, Moonlight, Drizzle, Fireflies, Swarm, Whisper.
- Playlist mode cycling through the calm modes on the shared clock.
- Crossfade on every mode change.
- Beat-triggered Drops mode with explicit, time-based afterglow.
- Runtime brightness and hue offset applied at output time.
- All seven tentacle headers driven, 16 LEDs per tentacle maximum.

### Changed
- Firmware renamed from JellyOS to JellyFloatOS; releases are cut from `v*` tags only.
- Calm modes first in the mode order, test modes last.
- Audio smoothing and the LED channel test run on wall-clock time instead of frame counts.
- WS2812 PIO program loaded once per PIO block; state machines are claimed.

### Fixed
- Out-of-bounds read in the default mode's tentacle loop.
- Noodle index bug in the ambient effect with more than four tentacles.
- Noodle PWM level clamped; driver classes made non-copyable; sign extension of microphone samples.

### Removed
- The abandoned MicroPython firmware and the stale committed UF2 binary.
