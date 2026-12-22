# Changelog

## 2.2.1 (2026-12-22)

Flash every board: the link, screen and tracker changes touch all of them.

- **Marauder V8 and Stamp-C5 out of beta** on the site, in the docs and the README.

- **V8 no longer sluggish.** The screen and the SD card now run in a task of their own. A full redraw
  used to hold up the master's loop for most of a second (slow passes of 750 to 1000 ms), which also
  made taps lag or get lost. The `v8` command shows whether the screen task is running.
- **M5Stack Stamp-C5 as a node.** New `stamp` build (4 MB, no PSRAM, the C5 node's Wi-Fi trim). The
  blue LED on G28 shows its state; there's no button, so pair it from the console or web UI.
  It doesn't ask the core to start PSRAM (it has none): that second probe crashed it at boot.
- **Firmware version on the screens:** the V8 and CYD SETTINGS title, the T-Embed SETTINGS
  header, and the Heltec's LoRa line all show it now.
- **Alert banner no longer flickers** on the V8 and CYD: only the age and device count are redrawn each second, in place.
- **Web page radar sweep** only turns while connected to a master; otherwise it holds still, line only (no trail).
- **V8 console at 921600 baud.** At 115200 the V8's USB-serial chip carries only ~11 KB/s, and
  printing the device list for the page held the master's loop for over a second. The web page
  and `sslog.py` try 921600 first on USB-serial boards and fall back to 115200 by themselves.
- **LED boards show they're running, with a stealth mode.** The Stamp-C5's blue LED, the Classic
  DevKit's GPIO 2 LED and the C5 DevKit's RGB LED stay lit (dim green on the RGB) while paired. EDIT
  on the node's card > LED: OFF is stealth (dark; IDENTIFY still flashes). FOLLOW MASTER uses the
  master's node-screens setting.
- **RING a tracker.** A RING button in a device's details (web page) and on a tracker's page
  (V8, CYD) makes an AirTag, another Find My item or a tracker on the Apple / Google standard
  (DULT) play its sound, so you can find one hidden on you. The board that hears it best
  connects for a few seconds. Trackers only ring for a stranger when they're away from their
  owner; the answer (ringing, refused, not a tracker, no connection) shows in the dialog,
  EVENTS and on the screens. Console: `ring <device id>`. On the web page RING sits next to THIS IS
  MINE at the bottom of the details, always in view.
- **Screen on after boot (V8 / CYD).** A screen set to OFF went dark right after the boot
  screen. It now stays on for one full window after boot (the auto-off time, or 30 s when set
  OFF), as after a touch. Stealth stays dark.
- **V8 battery: USB only when charging.** A freshly charged cell reads 4.1 V or more on its
  own, so the V8 said "USB" unplugged. It now says USB only when the gauge shows the charge
  rising (over about +1 %/h), and holds it until a real drain: three reads under about
  -3 %/h with the voltage 25 mV or more below where it sat on USB. A full cell settling
  after top-ups no longer flips the display between USB and 91 %. The
  status adds the cell voltage and the gauge's rate (`batt_mv`, `batt_rate`).
- **V8 battery reads full when full.** The gauge takes 4.20 V as full, but the V8's charger
  stops near 4.12 V, so a full cell read 91 %. The percentage is scaled so 4.13 V (about 92 %
  raw) shows 99 %.
- **SD card at power-up (V8).** The first mount after power-up could fail with the card
  answering, so the boot screen said "unformatted" until the 30 s retry mounted it. A failed
  mount now gets one more try at 4 MHz before the card is called unformatted.
- **Heartbeats every 5 s, as meant.** The report cycle and the heartbeat both run every 5 s
  and drift apart; a cycle a few ms early skipped the heartbeat to the next one, so it went
  out every 10 s. With a 20 s cutoff that left two chances, and a node scanning Bluetooth
  full time lost the master. A heartbeat now goes out when due within 300 ms.
- **Nodes hear the master's answer.** After each heartbeat a node now listens up to 1 s for
  the master's answer (it was 400 ms), and stops 40 ms after it comes, so the longer window
  costs Bluetooth time only when the master is slow. A T-Embed scanning Bluetooth full time
  missed most answers and lost the master in bursts (about 45 minutes every 4 hours). After
  8 s with no answer a node also checks in every second, with a longer listen, before the
  20 s cutoff. The status shows the quiet spells (`quiet`) and the master's answer time,
  last and most (`beat_ms`); a spell of 12 s or more is logged.
- **The laptop logger re-checks the speed.** If 20 lines in a row come out garbled (the speed
  check guessed wrong while the board was busy or restarting), `sslog.py` closes the port and
  checks the speed again.
- **ASK and RING on the screens.** A Bluetooth LE device's page on the V8 and CYD has ASK
  (the master connects and reads its name, maker, model, firmware, battery and services;
  the answer shows as "Asked" on the page) and, for a tracker, RING, greyed out when it's
  near its owner. Console: `ask <device id>`.
- **Trackers away from their owner.** SkySentinel now reads whether a tracker says its owner
  is close by: Find My's full-key frame, Google Find Hub's frame 0x41 (unwanted-tracking
  protection) and the near-owner bit of the Apple / Google standard (0xFCB2). Details show
  OWNER: away / near. A tracker away from its owner raises the red alert, and RING is off,
  with a note, for one near its owner (it won't ring for anyone else).
- **More headroom on the V8.** Its free internal memory dipped to 0 to 2 KB for moments
  (Wi-Fi and Bluetooth need that memory). The serial buffer is back to 8 KB, the SD card's
  record queue and the RING / ASK workers' stacks live in PSRAM, and ordinary allocations
  from 512 bytes go to PSRAM. A failed allocation is now logged (size, memory kind, who
  asked) and shown in the status as `allocfail`; the low-point line adds the largest free
  block.
- **No more flashing screens.** Every V8 and CYD screen was checked for the clear-and-redraw
  that blinks when numbers move; these now draw the moving part over itself: the dashboard tiles'
  counts, the title bar (GPS, battery, boards), the list titles ("1-6 of 42"), EVENTS' ages, a
  device's details (signal, seen, hits), SETTINGS' SD line, the SD page's count and the
  "Looking for master" dots. The Heltec's status lines too.
- **Screen off, auto-off and stealth.** Off is the backlight off and the panel asleep. Every
  screen board can be set ON, OFF (asleep until woken) or STEALTH (also LEDs and beeps off,
  alerts don't wake it), with auto-off after 30 s, 1, 5 or 15 minutes. Wake a V8 or CYD by
  holding a finger on the screen for half a second (that press does nothing else), a T-Embed
  with a button, a Heltec with a short press of PRG. The master's SETTINGS > *Alerts wake
  screens* (ALL / CRITICAL / NONE) is sent to the whole cluster. Set them on the web page
  (EDIT on a node's card; the V8's own on its card), on the V8 or CYD's SETTINGS > Screen,
  or from the CLUSTER screen: tap a node's row for its page (LOCATE, screen or LED, auto-off). The page redraws
  only what changes, so it doesn't flash as the node's row updates.
- **DEVICES and CLUSTER no longer flicker on the V8:** each row is drawn off-screen (it has PSRAM)
  and sent to the panel in one go. The row's pixels are kept in PSRAM, not the master's working memory.
- **No more phantom taps on the V8.** A tap needs 3 touch readings in a row at about the same
  spot. With the screen in its own task the panel is read every few ms, and single noisy readings
  were landing as taps (they turned Skimmers and Phones off right after a flash).
- **CLOSEST list no longer flickers** on the V8 and CYD: only the signal is redrawn each second.
- **Screen tiles need two taps** to turn a category on or off (the first shows "OFF?" for 3 s): a
  stray touch on the V8 or CYD dashboard was quietly switching categories off for the whole cluster.
- **Identify is easier to see** on boards with only an LED: it flashes twice a second (was four),
  and waiting-to-pair is a short blip every 2 s. Type `identify` in a board's own console to test it.
  The Classic DevKit now drives the blue LED on GPIO 2 (its board file named no LED, so it never flashed).
- **Zigbee / Thread listening starts on the C5 again.** The radio's callbacks are now registered
  before it's switched on; ESP-IDF 5.5 refused them afterwards, so 802.15.4 never started.
- **Portrait or landscape** on the V8 and the CYD: SETTINGS > *Display* > *Portrait*. Every screen has
  a layout for both: in portrait the tiles go two across, and DEVICES, EVENTS and CLUSTER
  get three lines a row. Each way round keeps its own touch setup (three crosses the first
  time). Console: `cyd screen portrait|landscape`.
- **Pair nodes from the V8's screen:** SETTINGS > *Pair a node* opens pairing and lists
  the nodes asking to join, with their code, ACCEPT and IGNORE (and OPEN / CLOSE).
- V8: the battery shows USB when it reads the charger with no cell (was a made-up 99%);
  no beep settings (no speaker).
- Long text on the small screens wraps instead of being cut off.
- **Web page, connected to a node: PAIR WITH A MASTER** in the NODE panel. It asks
  first (the node forgets its master and restarts), then waits to be paired.
- The V8's PAIR screen no longer flickers: only the countdown and signals redraw.
- **The master can have a name:** click its card in CLUSTER > NAME > SAVE, or `label <name>`
  (`label -` clears it). Shown on its card, in the CLUSTER lists on the CYD / T-Embed
  screens, and on the V8's SETTINGS.

## 2.2.0 (2026-12-08)

Flash the Marauder V8 (it becomes the master). The C5 DevKit that was the master goes
back to being a node: flash it too, then SETTINGS > ROLE > NODE and pair it to the V8.
Other nodes stay on 2.1.8.

- **Marauder V8 as the master (beta).** The CYD's touch dashboard on the V8's own
  2.8" screen (latest alert, tiles, closest devices, DEVICES / EVENTS / CLUSTER, settings),
  built straight from the master's table. Its SD card logs alerts and notices like the
  CYD's. GPS (finds the receiver's speed by itself), battery level from the fuel gauge,
  and a hardware check at start and on `v8`: I2C devices, gauge, PSRAM, SD card, GPS.
  SETTINGS > *Pair a node* opens pairing. Logging every device to the card is next.
- The master's `slowby` gains `screen` (time spent drawing the V8's screen).

## 2.1.9 (2026-12-07)

Flash the master only (it carries the web page). Nodes stay on 2.1.8.

- **The master stops sending the live device list a minute after the web page goes
  away.** A page used to leave it on until the next restart, so the master kept writing
  the list to USB every second for the laptop logger, which doesn't need it: about 170 ms
  of every second with a full table, and most of master.log. The page now renews it
  every 20 s; when it lapses, the list window and category go back to the defaults.
  A 2.1.8 page still works (it asks again 3 s after the list stops).
- **A full device table costs the master less.** Making room now frees 1/16 of the table
  per walk (was 1/64) and the walk itself does less work. With the table full the master
  had been skipping node reports to keep up (5881 frames in 3.6 days).

## 2.1.8 (2026-12-03)

Flash the master (it carries the web page) and the Heltec (GPS). Nodes on 2.1.6 or 2.1.7
still work; flash them to 2.1.8 when convenient for 2.1.7's node features (tire sensors on
the T-Embed, new attack-firmware names, CSA and SAE flood alarms).

- **GPS "clock jump" needs a real fix.** The clock check now only counts with 4 or more
  satellites in the fix. With fewer, the receiver's time comes from its own estimate and
  jumps when it reacquires (a false spoof alarm on the Heltec with 2 satellites).
- **LIVE DEVICES costs the master less.** Picking the 150 devices to send now takes one
  pass over the table instead of about 33, which mattered with SESSION and a full table.
- **The master reports where its time and memory go:** `slowby` (slow passes by the part
  of the loop that took longest), `heaplow` (the free-memory low point, when and during
  what), and a `[mem]` line when the low point drops under 40 KB. sscheck prints both.
- **Web page:** a busy port says so ("another program has it open") instead of "Failed to
  open serial port", and the LIVE DEVICES header matches the saved window when the page
  loads.
- **Build pinned to pioarduino 55.03.313** (Arduino-ESP32 3.3). The "stable" link now
  gives Arduino-ESP32 4.0, which this code doesn't build with yet. The first build after
  updating downloads that platform once.
- **Docs:** devices outside the surveillance categories aren't logged on the cluster
  until full logging on the V8 (console.md).

## 2.1.7 (2026-11-24)

Flash every board: the master for HISTORY's logging and the track fix, the T-Embed for
tire sensors, and every Wi-Fi / Bluetooth node for the new names and attack alarms. A
2.1.6 board still works in the cluster.

- **LIVE DEVICES: SESSION and category tiles.** SESSION lists everything since the master
  started. Clicking a category tile now lists only that category (the master filters, so
  it isn't crowded out); turning categories on or off is only in CATEGORIES, so a stray
  click no longer changes what the cluster scans. `devices` takes a window:
  `devices 3600`, `devices all`, and shows how long ago each was heard.
- **HISTORY page** (full width, in place of the live view): the detection log day by day from a CYD's SD card (through the master)
  or the master's own log. LAST 24 H / LAST 48 H / a calendar; DOWNLOAD asks first (the CYD
  pauses Classic Bluetooth while it sends) and only fetches what this browser doesn't have
  yet; totals, records per hour, search and filters, a per-device "seen on N days" view,
  CSV export, and it works offline with what was pulled before.
- **The detection log keeps every alert and notice once per device per day** (`seen
  today`), so history shows each day a device was around, and notices below 50 are
  logged too. Constraint, documented: the CYD logs alerts and notices only; logging
  every device waits for a Marauder V8 master.
- **The console shows its own version** next to the logo, and turns it amber with the
  board's version beside it ("2.1.7 · board 2.1.6") when the two don't match.
- **Fix: track points.** The log added a "track" row whenever the position moved about 5 m
  (meant to be 50 m), so a parked GPS's wander logged one a minute. Now 50 m, measured
  properly.
- **Tire pressure sensors (T-Embed CC1101).** Between band sweeps the CC1101 listens on
  315 MHz (or 433.92, SETTINGS > Tire sensors) and decodes Toyota / Lexus, Ford,
  Hyundai / Kia (VDO), Jeep / Chrysler, Hyundai / Honda (TRW), Kia, Honda, GM (Schrader)
  and other Schrader sensors. Each tire is a Vehicles device with its fixed ID and
  pressure, so a car that goes where you go raises a following alert. Mark your own
  car's four tires THIS IS MINE. Not yet tried on hardware.
- **New attack alarms:** forged channel-switch beacons (`csa_spoof`) and WPA3 handshake
  floods (`sae_flood`), with banners, log records and CYD / T-Embed alerts.
- **More pentest gear by name:** Evil-M5Project, Bruce and GhostESP's stock device and
  network names, Marauder's evil portal default (weak), and Chameleon Ultra / Lite RFID
  cloners.
- **From Evil-M5Project** (identifiers only): `HC-03` skimmer modules and the modules'
  stock address blocks as a confidence boost; AirPods 4 / 4 ANC / Pro 2 USB-C / Pro 3 /
  Max USB-C; iPhone Instant Hotspot with battery and bars; AirPlay targets with their
  address.
- **Screenshots** on the website's home page and in the README, and a README reworked
  into a short front page with the reference material in `docs/`.
- **Phones:** the website's "wrong browser for USB" bar now shows only on the install page
  (and in the console), not on every page; the console's status pills wrap on a phone
  instead of running off the screen.
## 2.1.6 (2026-11-21)

Flash every board, master included: categories are 32 bits now, and the master is what
carries the new ones to the nodes. A 2.1.5 board still works in the cluster; it just
won't report Cameras or Smart home.

- **T-Embed boot screen,** like the CYD's: the big SkySentinel logo, then a line for each
  thing that started (radios, the CC1101, battery, pairing, build date) and the release.
  It stays up 3 s after the last line, or until the wheel or a button is touched.
- **More detection sources** (details in [docs/detection.md](docs/detection.md)):
  - **Wi-Fi Direct and Apple AWDL** on every Wi-Fi node: iPhones, iPads and Macs doing
    AirDrop / AirPlay (Phones), and printers, TVs and phones sharing over Wi-Fi Direct.
  - **More Bluetooth makers:** GoPro, Wyze and Arlo (Cameras); 13 car makers' phone keys
    and app links; Segway-Ninebot, VanMoof and Shimano e-bikes and scooters (Vehicles);
    Poly / Plantronics, GN Hearing and Sonos (Audio); Amazon.
  - **Smart home mesh: Zigbee and Thread / Matter** on the C5 nodes' 802.15.4 receiver, a
    new category with its own radio filter on the device list. Off by default (it takes
    10% of each C5 node's radio) and not yet tried on hardware.
  - **GPS jamming and spoofing** on the Heltec: satellites drowned, the position or clock
    jumping, or every satellite equally (or impossibly) strong. Red banner, detection
    log, CYD alert.
- **Cameras: a category of its own.** Ring, Hikvision, Verkada, Wyze, Arlo, Axis and
  Blink now count as Cameras (their own tile, toggle and count), not ALPR or Other.
  Genetec (AutoVu ALPR) stays ALPR. Cameras are weak matches, never alert alone, and
  aren't counted as surveillance; they're on by default, including on a board upgrading
  with saved category choices.
- **Category masks are 32 bits** (were 16, and all 16 were taken). On the wire the extra
  bits ride in an optional trailing field, so a 2.1.5 board still parses everything: a
  2.1.5 node under a newer master never sees Cameras, and a newer node under a 2.1.5
  master keeps Cameras on. Flash every board to get the category everywhere.

## 2.1.5 (2026-11-19)

Flash every board, master included: the master is what counts a node's late retries
as delivered. A 2.1.4 master still works with 2.1.5 nodes, it just ignores their retries.

- **Classic nodes (CYD, DevKit) no longer lose frames in waves.** The DevKit lost 10-15%
  of its frames for about 50 minutes every 2.5-3 hours, day and night. Cause: the C5
  master gives Bluetooth the radio for 1.5 s of every 10 s, frames that land in that
  slice can go unacknowledged, and the DevKit's 5 s heartbeat drifted slowly into and out
  of step with it (in step 30% of the time). With the master's own scanning off overnight,
  both classic boards lost nothing for 14 hours. Now classic nodes:
  - send one frame at a time, as the C5 / S3 nodes have since 2.1.4;
  - resend a frame the master didn't acknowledge, once, 1.6 s later (past the slice),
    marked as a retry so the master fills the gap instead of counting it lost;
  - send each heartbeat up to 0.7 s late at random, so they can't sit in step with the
    master's cycle.
  - Status lines show `retries` and `retry_ok`.
- **Classic nodes' stuck-frame check is progress-based**, like the C5 / S3 one: it restarts
  only when no frame has finished for 5 s, not whenever frames have been waiting that long.
- The master's own scanning (`local on`) can stay on.
- **More signatures, from Dragon Detector** (identifiers only; credits in docs/detection.md and
  `ss_sigdata.h`):
  - Flock's BLE accessory service (128-bit UUID e8ccbb38-...), a strong ALPR match. 128-bit
    service UUIDs are now read from adverts, not just counted.
  - Flipper Zero by what it sends, so a renamed one still shows: its case-color service
    UUID (0x3080 to 0x3083), Flipper Devices' maker ID 0x0E29, its 0C:FA:22 address block
    and its appearance value. Any two together score higher than the name alone.
  - Camera makers by address block, named in the details (Hikvision, Verkada, Wyze, Arlo,
    Axis, Blink): weak, and filed as ordinary Wi-Fi / BLE so they don't fill the ALPR
    count. Genetec (AutoVu ALPR) is the exception: weak ALPR, like Ring. 82 blocks, all
    from the IEEE registry.
  - Facebook services FEB7 / FEB8 (weak alone, like Meta's maker ID); Luxottica's maker ID
    with any Meta service is the surest Ray-Ban / Oakley Meta match.
  - Apple's Find My accessory service FD44, a weak tracker hint.

## 2.1.4 (2026-11-17)

**Fixes the T-Embed's stuck-frame restarts.** On 2.1.3 a T-Embed could restart itself
every few minutes (once a minute at worst) when frames stuck in its Wi-Fi driver. With this
release it ran 24 hours with none, and so did the Heltec (which had 4 to 9 a day). The fix
is in the C5 / S3 node firmware (T-Embed, Heltec, C5 nodes); the master and the classic
boards (CYD, DevKit) only change version number. Flash everything anyway so every board
reports 2.1.4 (a board on another release shows orange in the console's details).

Known issue (recovers on its own): a DevKit at the edge of the link still loses frames in
waves of 20 to 40 minutes; it no longer drops off the cluster over it.


- **Stuck-frame restarts explain themselves (C5 / S3 nodes):** a node now restarts only
  when no frame at all has finished for 3 s (5 s on Long Range), instead of when one has
  been waiting that long, so frames queued behind ones that do finish no longer count.
  Before restarting it logs the context (`[link] stuck context: ...`): the channel the
  radio was on and the link channel, the last channel switch (when, from, to), the last
  send, the last frame that finished, whether Bluetooth was scanning, and how long frames
  had been waiting. The same is saved through the restart and logged at boot
  (`[boot] last stuck: ...`). Chasing the T-Embed's stuck restarts (4 to 9 an hour on
  some days, none on others; more with Bluetooth off, so more time hopping Wi-Fi channels).
- **Fix for the T-Embed's stuck frames:** the new context showed every one the same way:
  the radio hopped back to the link channel, 3 ms later the node handed its heartbeat and
  sightings to the driver back to back, the first finished 4 ms later and the rest never
  did, with Bluetooth scanning again (it came back after 50 ms whether the frames had gone
  or not). Nodes now hand frames over one at a time (waiting up to 40 ms for the previous
  one), keep Bluetooth paused until they've actually gone (up to 300 ms), and let the radio
  settle 5 ms after hopping home before sending. The Heltec had no stuck restarts at all
  overnight with the smarter check alone.

## 2.1.3 (2026-11-13)

**T-Embed CC1101 is no longer beta.** Every board now reports exactly which build it runs,
the cluster picks its own channel, and the master keeps up with a flood and with a CYD.
Every board needs this release: nodes now follow the master between channels 1, 6 and 11,
and an older node only ever looks on 6. Flash the nodes first, the master last.

Known issues (both recover on their own):
- The Heltec Wireless Tracker restarts itself when frames stick in the Wi-Fi driver,
  about every 1.5 to 2.5 hours (the T-Embed and C5 boards don't). Suspects: its LoRa or GPS.
- A DevKit at the edge of the link loses frames in waves of 20 to 40 minutes; it no
  longer drops off the cluster over it.

- **T-Embed: six pages.** New **ALERTS** (the cluster's latest alert, what's of concern
  nearby, recent events; from the master with each report), **HISTORY** (the last 10
  minutes of each sub-GHz band) and **FOXHUNT** (pick a sub-GHz band or a Bluetooth device
  this board hears, then walk toward it: a big live signal number, a peak-hold bar and
  the LED ring as a meter). HOME shows the cluster's latest alert too.
- **T-Embed night theme:** red on black like the CYD's, with its own screen brightness
  and a dimmer LED ring (SETTINGS > Theme).
- **T-Embed LED ring:** a new alert from the cluster pulses it (its own color) for as long as
  SETTINGS > Alert flash says: 10 s, 30 s (default), 1 min, 5 min or until a button; any
  button press stops it, so it doubles as "seen".
- **Cluster cards redone:** each board's card is a glance (status dot, link bars, loss and
  memory meters, its job as chips, and a warning strip only when something needs a look);
  click a card for everything about it in a window like EDIT's: link, health, radio
  driver, scanning, and the EDIT, IDENTIFY, REBOOT and FORGET buttons.
- **Loss over the last 10 minutes:** the card's loss meter and warning use the last 10
  minutes, so a board that lost frames early and has been clean since stops looking bad.
  The details window shows the last 10 minutes, the last hour and the total since the
  master started. The master keeps these windows itself and puts them in its status line
  (`l10`, `l60`, tenths of a percent, with `l10s` / `l60s` seconds of history), so they
  survive a page reload, land in the logger's master.log, and `sscheck.sh` prints them as
  "lately". With an older master the page works them out from what it sees.
- **Which build is on each board:** every firmware is stamped with when it was built
  (tools/build_stamp.py, run by PlatformIO). Boards send their release and build stamp in
  the heartbeat and status line; the details window shows "firmware 2.1.3 · built
  20261113" (orange when it differs from the master's) and `sscheck.sh` prints it.
- **CYD and DevKit report their health:** the classic firmware now sends free memory, why
  it last started and how many times it lost the master, like the C5 and S3 boards
  always did (the page showed "not sent").
- **The cluster picks its own channel:** the link (ESP-NOW and the master's Wi-Fi page) can
  now be on channel 1, 6 or 11 instead of always 6. The master surveys what the nodes hear
  on 2.4 GHz and weighs it the way it hurts the link: a strong network on an overlapping
  channel (a hotspot on 7 next to 6) counts most, one on the same channel much less.
  Automatic by default: it checks every 10 minutes (the first after 10 minutes up), moves
  at most once every 6 hours, and only when another channel is clearly better (a lossy
  link makes it readier). LINK CH on the cluster panel shows the survey, what's crowding
  each channel, the last move, and buttons for AUTOMATIC, CH 1 / 6 / 11 (stay there) and
  SURVEY NOW. The master tells the nodes, moves a few seconds later, and its Wi-Fi page
  moves with it. A node that misses the move, or restarts, looks for the master on each
  channel in turn (the last one first); a new board being paired does the same. Every
  board needs this firmware: an older node only ever looks on 6.
  The window answers a click at once ("Asked the master to move to channel 1…"), then
  shows the master's reply and "Done" when the move finishes.
- **Routers filed under their real channel:** a strong router is also heard on the
  channels next to it, and it was filed under whichever channel the board was tuned to
  (a hotspot on 7 showed as 9). Its beacon states its channel, and that's what's used now;
  its other frames heard next door no longer move it. The link survey also uses the board
  that hears each one best.
- **Steadier channel choice:** the first night flipped the link 11 -> 6 -> 11 -> 6, once
  every 6 hours, because a 15-minute survey swung wildly (one channel scored 32 to 130
  in a day). Now the survey is averaged over about an hour, a better channel has to win
  three checks in a row (30 minutes), and the master remembers the link's measured loss
  on each channel it has used and won't move back to one where the link did worse. LINK
  CH shows the hour average, the latest snapshot, the measured loss per channel, which
  way it's leaning, and anything it turned down.
- **Classic nodes wait for the master's answer:** after each heartbeat the CYD and DevKit
  stay on the master's channel until its answer arrives (up to 400 ms, like the C5/S3
  nodes) instead of 60 ms. A DevKit missed every answer for 45 s about once an hour and
  re-paired, though the master heard it fine. After 15 s without hearing the master they
  also stop hopping and pause Classic Bluetooth until they do.
- **Stuck-frame restart limit 3 s (was 1.5 s)** on the C5/S3 boards outside Long Range:
  a Heltec doing LoRa, GPS and Bluetooth tripped it about four times a night.
- **The master no longer chokes on the CYD's dashboard:** the "live devices" page it
  builds for a CYD on every heartbeat (once a second) ranked each listed device by walking
  the whole table again: about 70 ms of slow PSRAM reads per heartbeat, so frames from
  the nodes piled up and got dropped, worst for the CYD itself. It now keeps the top rows
  in one pass. The dashboard's per-category counts are one pass instead of one per
  category. The master's status carries `rxt`: milliseconds spent on node frames since
  the last status (receive, heartbeats with their replies, sightings, other), frame
  counts, and passes over the filing budget.
- **Device lookups are fast:** finding a device walked the whole table (2,048 entries in
  slow PSRAM on the master), twice per sighting, so each one cost around a millisecond and
  the master fell behind its nodes under a flood and for minutes after every start (24
  frames dropped, 4,245 sightings skipped). An address index in internal RAM (8 KB on the
  master, 1 KB on boards without PSRAM) makes it a lookup or two. When the table is full,
  eviction now frees the stalest 1/64 of it in one pass (fakes first, as before) instead
  of walking the table for every new device.
- **A flood no longer blinds the cluster:** a beacon / Bluetooth spam tool next to the
  master (every fake a new device, from every node at once) stalled the master for about
  a second per pass; its queue from the nodes overflowed (419 frames) and every node's
  loss spiked. The master now files sightings for at most 40 ms a pass and skips the
  rest (counted: "flood skipped" in its details, `shed` in its status, a log line every
  10 s), while heartbeats and everything else are still handled. Strong matches, anything
  50%+ confident and sub-GHz bursts are always filed; only ordinary sightings (reported
  again within seconds) are skipped. The first minute or two after the master starts
  looks the same (every device is new to it), so a few hundred skipped then is normal. Nodes pace their
  reports to 10 a second when their buffer fills. The spam alerts still fire.
- **Every sub-GHz burst is logged:** the master writes one line per burst (time, band,
  strength, which board heard it), page connected or not, so an overnight master.log keeps
  a timeline of fob presses, sensors and passing vehicles. `sscheck.sh` sums them per band
  with the last one.
- **The website shows each board's build:** the flash page and downloads list the release
  and build time for every board ("2.1.3 · built 20261113"), the same line the
  console's details window shows for a running board, so you can tell whether a board is
  on the published build. The console's FIRMWARE list shows it too.
- **T-Embed CC1101 out of beta** on the site, in the docs and the README.
- **Hover help:** the card meters, job chips, warnings, and every row and section of the
  details window explain themselves on hover (dotted underline = there's help).
- **Wi-Fi driver numbers from every node:** the heartbeat carries the slowest send the
  driver confirmed and how long frames were stuck before the last stuck-frames restart
  (esp-idf #19269). On each node's card on the page and in `sscheck.sh`, for nodes far
  from a laptop.

## 2.1.2 (November 10, 2026)
Polish on top of 2.1.1.

- **Website:** the T-Embed CC1101's card and how-to describe the 314.35 MHz band, the
  settings and power menus, the LED ring and the Sub-GHz category (still beta while it's
  being tested).
- **T-Embed header:** the SkySentinel logo stays top left when the node has a name; the
  name shows on the right, before the battery (it had replaced the logo).
- **T-Embed pairing screens:** centered, with the logo; the hint no longer runs off the
  screen; drawn once per change instead of every second (it flickered).
- **Port list:** the browser's serial port picker (console, FIRMWARE page and web
  installer) lists only ESP32 boards: Espressif's own USB, CH340 / CH9102, CP210x and FTDI.
  The `ttyS` entries are gone.
- **DevKit flashing:** `pio run -e classic -t upload` uses 115200 baud; the CP2102 kept
  failing at the default speed.
- **Heltec screen:** the SkySentinel logo (as on the CYD, the T-Embed and the web console)
  on its start screen and, at half size, in its header and on the pairing screen.

## 2.1.1 (November 10, 2026)

### Important fix
- **Web installer:** a Fresh install on an ESP32-S3 board (Heltec, T-Embed) wrote the full
  image at the wrong address after erasing the chip, leaving the board with no bootloader
  (dark screen, nothing runs; a USB flash recovers it). The installer and the console's
  FIRMWARE page now recognize full images by their partition table, and refuse to write
  a file that doesn't match the kind picked.

### Sub-GHz (T-Embed CC1101)
- **In LIVE DEVICES:** bursts reach the master and show as one row per band ("Sub-GHz
  bursts: Ford fobs, tire sensors", ADDRESS 315 MHz) in a new **Sub-GHz** category, on by
  default. A row is a band, not a device: bursts carry no ID until they're decoded.
- **Radio filter** next to the search box: all, Wi-Fi, Bluetooth LE, Classic BT, LoRa or
  Sub-GHz.
- **314.35 MHz band:** Toyota / Lexus smart keys (e.g. HYQ14FBA) send at 314.3 MHz,
  outside the 315 MHz look. Bands are labeled with what usually uses them (Ford fobs at
  315 MHz, e.g. N5F-A08TAA).
- **Far fewer false bursts:** a burst must now be loud *and* last: by default 30 dB over
  the band's quiet level for at least 15 ms. Single 2.5 ms spikes (the board's own radio,
  the screen, USB) had shown as bursts on every band every few seconds. Both are settings
  (10 to 30 dB; 2.5, 7.5, 15, 20 or 30 ms).

### T-Embed CC1101
- **Screen:** no more flicker (each strip is drawn in memory, then sent whole), the
  SkySentinel logo in the header as on the CYD and the web console, and one click of the
  wheel per page (was 2 to 3).
- **POWER menu** (hold BACK 2 s), as in Bruce: Screen off (keeps scanning), Deep sleep
  (BACK wakes it), Power off (battery disconnected, USB turns it on), Restart. A press of
  BACK still turns the screen off and on.
- **SETTINGS menu** (hold the wheel 1 s): brightness, screen timeout, start page, turn the
  screen around, LED ring alerts (a color per alert, or off) and their brightness, burst
  loudness and length, bands to watch, jamming alerts to the master.
- **LED ring = alert light:** solid while jammed (red), a flash per burst (blue), a slow
  blink while looking for the master (yellow).

### Reliability
- **Nodes at the edge of range** (link -78 dBm or worse when the master was lost) no
  longer restart every minute while looking for it: they keep calling and restart only
  after 5 minutes. A sudden loss on a strong link still gets the quick restart.
- **Long Range at the edge:** the stuck-frames restart waits 5 s on a Long Range link (was
  1.5 s): at -88 to -94 dBm the driver retries each frame many times at the slowest rate,
  and frames that were only slow restarted a working node every minute or two. Status
  shows `tx_wait_max`. (Far-side test: the restarts dropped from about 1 every 3 minutes
  to about 1 every 1.5 hours; the far side still proved past this board's reach.)
- **Classic boards use less memory:** the sighting queue is 32 on a CYD (was 64) and 48 on
  a DevKit (was 96), and the loop stack is 6 KB (was 8 KB; the CYD's loop never used more
  than about 3.2 KB in a day). The CYD's lowest free memory over a day rose from about
  12.3 KB to 17.5 KB, plus the 2 KB from the stack. Status shows `loop_stack_min`.

### Fixed
- **MAKER for trackers:** a Chipolo showed as "Apple" (its Find My adverts carry Apple's
  company number). Trackers the signature identifies now show their own brand (Chipolo,
  Tile, Samsung), and the details say whose company number the advert carries.
- CYD: the Vehicles category had no short name or color on the dashboard (blank label).

## 2.1 (November 2026)

### New
- **MeshCore** on the Heltec LoRa node: companions, repeaters, room servers and sensors
  from their adverts (name, kind, position if shared, repeater hops). Other MeshCore
  traffic is counted.
- **LoRa channel picker** (CLUSTER → EDIT → LORA, or `node <ID> lora <mode> [slot]`):
  AUTO takes turns (LongFast, MediumFast, MeshCore, LoRaWAN), or pin the radio to any
  Meshtastic preset (with an optional frequency slot), MeshCore or LoRaWAN.
- **Per-node link** (CLUSTER → EDIT → LINK TO THE MASTER, or `node <ID> link
  auto|normal|lr250|lr500`): mix normal and Long Range nodes in one cluster.
- **EVERYTHING job** for a node in another room or at the edge: it scans the whole plan on
  its own, and the other nodes split the work as if it weren't there.
- **Which node hears it:** a NODE column in the device list (the board that hears it best,
  and how many hear it), "heard by" in new-device events, and HEARD BY in device details.
- **Logging tools:** `tools/sslog.py` now has a command mailbox (`~/name.cmd`) so nothing
  else opens a board's port; `tools/sscheck.sh` prints a one-screen cluster health check.
- **`bletest`** serial command: a 3-minute Bluetooth self-test for any C5 / S3 board.

### Much better Bluetooth
- **ESP32-C5:** part-time BLE scan windows (e.g. 35 ms of 100) hear almost nothing on a C5
  (2 to 3% of full-time, measured on two boards). C5 boards now listen full-time in blocks:
  3.5 s of every 10 on a node, 1.5 s of every 10 on a master. A C5 master hears about 6x
  more Bluetooth than in 2.0; a C5 node on BOTH / EVERYTHING went from nothing to hundreds
  of adverts a minute.
- **Heltec (ESP32-S3):** its scan was stopped and restarted around every report to the
  master (once a second), which left it hearing about 5% of what it could. Bluetooth now
  steps aside only while frames leave: about 7x more Bluetooth heard.

### Reliability
- **esp-idf #19269 (frames stuck in the Wi-Fi driver):**
  - the C5/S3 recovery now covers the normal link too;
  - classic ESP32 boards (CYD, DevKit) get the same recovery (a CYD had been slowly losing
    send slots over a day);
  - fewer occurrences: Bluetooth pauses briefly for each send, and nodes report every 5 s
    (dashboards 1 s). The Heltec went from several restarts a day to about one in two days.
- **Long Range rejoin:** nodes remember "use LR" across their own restarts and keep
  calling in both modes; the master answers a joining node in both. A node at the far side
  no longer gets stranded when it restarts while the master is away.
- **Classic nodes** wait 45 s (was 20 s) without hearing the master before re-pairing: the
  DevKit went from re-pairing every 20 to 30 minutes to a few times a day.
- **Master USB self-heal:** the C5 master's USB output could stop (scanning carried on)
  until a reset; it now detects a stuck send buffer and restarts the USB transmitter.
- **GPS events** debounced: a fix that comes and goes indoors is reported once.
- Restart reasons: every board logs `[boot] reset reason N, restart tag ... -> why`;
  stuck-frames restarts show as `stuck_tx`.

### Fixed
- The master's own Bluetooth no longer crowds out its nodes' frames (classic nodes had
  been losing about a quarter of theirs right after the C5 Bluetooth change).
- A dashboard CYD no longer falls back to "Waiting for dashboard data" now and then.

## 2.0 (November 3, 2026)
Ground-up rewrite: multi-board clusters over encrypted ESP-NOW, web console, CYD touch
dashboard, LoRa (Meshtastic, LoRaWAN), Long Range link, detection log, web installer.
The original single-board CYD sketch is v0.5.9 on the `legacy-cyd` branch.
