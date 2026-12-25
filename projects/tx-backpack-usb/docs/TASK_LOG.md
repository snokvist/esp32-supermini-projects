# Task Log - tx-backpack-usb

Use this file as a running implementation log.

## Entries

### 2026-05-01 - Project Created

- Extracted from `snokvist/Backpack` (#24), then trimmed (#25)

### 2026-12-25 - Host link fixes, firmware consolidation, ELRS receiver support

Fixed:

- MSP parser wrote past its 64-byte buffer when a frame declared a longer
  payload. Any ESP-NOW sender in range could trigger it. Oversize frames are
  now rejected and the buffer holds a full 66-byte CRSF frame.
- Frames from unbound senders are dropped before parsing.
- Device → host streams stopped for as long as the host kept sending, because
  any host byte paused them for 500 ms. They now pause only while a host frame
  is part-way in.
- Sniffer kept one frame and sent at most 10 per second. It now queues 16 and
  sends as fast as USB accepts them.
- Peer frames were written to USB from the WiFi task and delivered twice in
  bound mode. All USB writes now happen in `loop()`.
- Promiscuous mode hid the bound peer's telemetry from the host.
- CRSF passthrough dropped USB → receiver data whenever the UART was busy, so a
  receiver could not be flashed through it. It now waits instead.
- WiFi credential copies and the MAVLink UDP read are bounded.

Ported by hand from unmerged `snokvist/Backpack` branches:

- `feature/parser-state-quiet-gate`: `MSP::frameInProgress()`
- `feature/wired-crsf-runtime-ctrl`: `0x46` wired receiver on/off, `0x47`
  diagnostics (extended with three counters)

ELRS receiver on GPIO 20/21:

- Link statistics are no longer overwritten by RC frames
- Parsing keeps up with a full UART buffer after an OLED refresh
- Wiring, receiver setup and bring-up in `HARDWARE.md`

Validation:

- `pio run` and `pio test -e native` pass (address and undefined-behaviour
  sanitizers on)
- **Not flashed.** No board was available, so nothing here is confirmed on
  hardware

Next steps:

- USB replug while the board stays powered, using a self-powered hub and
  unplugging its upstream cable (not the 5V pin, see `HARDWARE.md`). Do it once
  with the stream idle and once mid-stream; data must resume. HWCDC needs a
  nudge here (`USB_TX_STALL_MS` in `Tx_main.cpp`), so far only checked against
  its source
- Flash and check: version reply, sniffer in all three modes, telemetry while
  head tracking streams at 25 Hz, `diag`, wired on/off across a reboot
- Connect an ELRS receiver and follow the `HARDWARE.md` checklist
- Known, not fixed: in MAVLink WiFi mode a full USB buffer can block `loop()`
  (`lib/MAVLink/MAVLink.cpp`, unguarded `Serial.write`)
- Deferred: custom receiver firmware that scans for unknown transmitters, and
  using a receiver as a transmitter

### 2026-12-25 - Hardware verification

Setup: ESP32-C3 SuperMini, RadioMaster XR2 (2.4 GHz) on GPIO 20/21, a
transmitter on ExpressLRS 3.5.x with its backpack set to ESPNOW, a Linux PC and
a Galaxy S22 (Android 16).

Found and fixed (`fe76044`), measured by streaming known data from the XR2's
bootloader through passthrough:

- Receiver → host data was lost during OLED refreshes: 18 of 27 4 kB packets
  before, 0 of 92 after
- Data ending on a full 64-byte USB packet reached the host late: 5 of 7840
  packets before, 0 of 7845 after

Seen on hardware:

- Flash with separate bootloader, partition and app images; stable enumeration
- `version`, `diag`, sniffer off / bound / promiscuous
- Backpack telemetry in bound and promiscuous mode, about -40 dBm
- XR2 flashed with ExpressLRS 3.5.6 through CRSF passthrough
- `0x0044` frames, RC channels, negative RSSI, over 8000 frames with 0 invalid
  and 0 dropped. Transmitter off: channels stop and LQ goes to 0; both recover
- `wired off` survives a reboot; `wired on` restores the stream
- App: negative RSSI on both link cards; channels clear 3 s after the last
  frame; Promiscuous picked 0 to 1 s after connecting sticks (5 of 5); telemetry
  stays at 4.2/s during 25 Hz head tracking; Promiscuous is restored after
  unplugging and replugging the phone cable; the backpack link card clears about
  3 s after the transmitter goes off (it used to keep showing LQ 100) and recovers
- Final build after review: normal mode with 0 CRC errors, passthrough with 3124
  valid CRSF frames in 15 s, and the BOOT hold in both directions

Seen on hardware, but tested another way than planned:

- USB replug with the board powered, once idle and twice mid-stream: data
  resumed each time with 0 CRC errors. Done by switching the PC's USB port off
  and on, **not by pulling a cable**, as no self-powered hub was available
- App: a sniffed peer expires after 30 s. The peer was silenced by turning the
  sniffer off, not by turning the transmitter off

Not seen on hardware:

- Pulling the upstream cable of a self-powered hub
- Flashing a receiver over WiFi: the XR2 did not run ExpressLRS beforehand
- `MSP_WAYBEAM_INJECT_CRSF`, rebinding, VTX control and MAVLink mode

Known, not fixed:

- Passthrough: a host burst over 4096 bytes can lose data

### 2026-12-25 - Known issues

- A short BOOT tap in passthrough saved a WiFi request that only took effect
  after leaving passthrough: the board then started in WiFi mode, with wired data
  but no backpack telemetry. The tap is now ignored in passthrough. This had
  happened in the final build check above
- Passthrough discards its backlog once the USB buffer has been full for 250 ms,
  so a host that opens the port later gets at most about 2 kB of old data (was 6)
- MAVLink WiFi mode drops an uplink packet that doesn't fit in the USB buffer
  instead of blocking `loop()`

Seen on hardware: BOOT tap in passthrough, then the 5 s hold, returned to normal
mode with backpack telemetry (34 frames in 8 s, 0 CRC errors). After 5 s without
a reader, passthrough delivered live data with no backlog.

The bench XR2 now has **Force telemetry off** set, so it doesn't compete with
other receivers on the same binding phrase. With no other receiver linked, the
transmitter's backpack then sends no link statistics.

### 2026-12-25 - Remaining trials

Seen on hardware (board on the phone, transmitter and XR2 on):

- MAVLink WiFi mode: 20 of 20 packets passed on with a USB reader. With no
  reader, 94 of 600 were accepted, the rest dropped, and `loop()` kept running.
  The old firmware was not run as a comparison
- `drops_up` in `/mavlink` (added after that run) counts them: of 600 sent with
  no reader, 92 passed on and 497 dropped. The other 11 were probably lost
  over WiFi
- WiFi update: uploading the same firmware took 16 s, then normal mode
- Bind to an address and to a phrase: the transmitter's backpack answered 0 VTX
  requests; after a reset it answered all of them (6 of 6, 4 of 4)
- VTX change: the transmitter resent its setting three times. Only its own
  current values were sent; for a real change see the next entry
- Telemetry modes Off, ESP-NOW and WiFi
- Drone with ELRS telemetry on, transmitter's backpack on ESPNOW: link
  statistics, battery, attitude and flight mode reach the host and keep updating
  (read for 30 s). Values were not compared with the flight controller here; for
  battery voltage see the next entry

Notes:

- `ESP.restart()` doesn't drop USB on the S22. The sniffer is off after a
  restart, so a host must check the mode, not only the USB connection
- `diag` "sent" means handed to the radio, not received: it counted 83 sent and
  0 failed while bound to an address nobody has
- ExpressLRS 3.5.6 uses only band and channel from a backpack VTX change. It
  ignores power and pit mode (from its source)
- ExpressLRS 3.5.6 goes back to the sticks 1 s after the last head-tracking
  value (from its source). Unplugging the board while head tracking runs
  doesn't leave the channels stuck, but they jump back

### 2026-12-25 - Real VTX change

Seen on hardware: host app on the phone, this board, a transmitter with
ExpressLRS 3.5.6, and a Betaflight 4.5.0 drone with a SmartAudio video
transmitter. The channel was read from the flight controller over USB, and the
picture was checked in the goggles.

| Sent | On the drone | Time to arrive | Picture |
|---|---|---|---|
| Raceband 5 | 5806 MHz | about 4 s | only after the transmitter was set to power 1 and pit mode off |
| Raceband 6 | 5843 MHz | about 17 s | yes |

Each change was sent once. The link between transmitter and drone dropped 7
times in 7 minutes, cause not known. A drop was also logged by the time each
change arrived, so the times may depend on the drops.

Notes:

- The transmitter sends its own power and pit mode along with the channel. It
  was set to power 5 with pit mode on. The drone went into pit mode, and its
  power fell back to 0, as its VTX table has only two levels
- The VTX setting a host reads back is the transmitter's. It showed Raceband 6
  about 12 s before the drone changed
- After its battery was plugged in, the drone was on Raceband 1, the
  transmitter's setting, and no longer on its own Raceband 6. Its VTX table has
  no frequency for that channel
- Betaflight's `TELEMETRY` feature was off on this drone. It was switched on
  before the test, as it is believed to be needed. A change with it off was not
  tried
- Battery voltage at the host matched the flight controller (11.80 and 11.81 V)

Not tried: other channels and bands, other drones, and whether the drone keeps
the setting after a power cycle.
