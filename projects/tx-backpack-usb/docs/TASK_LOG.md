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
