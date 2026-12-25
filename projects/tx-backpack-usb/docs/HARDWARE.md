# Hardware Notes - tx-backpack-usb

## Target Board

- Board: ESP32-C3 SuperMini
- Environment: `tx-backpack-usb`
- USB: native USB-CDC (`303a:1001`), usually `/dev/ttyACM0`

## Pin Map

| Pin | Function |
|---|---|
| GPIO 4 / 5 | OLED SDA / SCL (optional SSD1306, `0x3C`) |
| GPIO 8 | Status LED |
| GPIO 9 | BOOT button (strap pin) |
| GPIO 20 | Wired CRSF RX: connect to receiver **TX** |
| GPIO 21 | Wired CRSF TX: connect to receiver **RX** |

## Adding an ELRS receiver

A normal ExpressLRS receiver on GPIO 20/21 lets the app show what the radio
link itself looks like: uplink RSSI, LQ, SNR and the 16 RC channels. The
backpack link alone only carries what the handset chooses to forward.

Any receiver with a serial CRSF output works. No custom receiver firmware is
needed.

### Wiring

| Receiver | SuperMini |
|---|---|
| 5V | 5V |
| GND | GND |
| TX | GPIO 20 |
| RX | GPIO 21 |

The signals are 3.3 V. Check that the receiver accepts 5 V supply; some small
ones are 3.3 V only. RX → GPIO 21 is only needed to inject telemetry
(`MSP_WAYBEAM_INJECT_CRSF`); leave it off for listening.

On many SuperMini boards the 5V pin is wired straight to USB 5 V. Don't feed an
external 5 V supply into it while a computer or phone is plugged in, or it can
backfeed the USB port.

### Receiver setup

1. Same ExpressLRS major version and binding phrase as the transmitter.
2. Serial protocol **CRSF**, baud **420000** (the defaults).
3. If another receiver uses the same binding phrase at the same time, such as
   the one in the vehicle, turn **Force telemetry off** on in this receiver's
   web page. Otherwise both reply in the same time slot and corrupt each
   other's telemetry. With it on and no other receiver linked, the backpack
   link has no data to show.
4. If the transmitter uses Model Match, set the same receiver ID here, or turn Model
   Match off on both the transmitter and this receiver. On a mismatch the
   receiver goes silent on its UART once it links.

This receiver only follows the transmitter it is bound to. It does not scan
for unknown ExpressLRS transmitters.

### Flashing the receiver

Build the firmware for the exact receiver model, with your binding phrase, in
ExpressLRS Configurator. A wrong target can leave the receiver unbootable.

**Over WiFi (preferred).** Works if the receiver already runs ExpressLRS:

1. Power it with the transmitter off. After about 60 s it opens the WiFi
   network `ExpressLRS RX`, password `expresslrs`. If it was built without the
   WiFi timer, link it and use **Enable Rx WiFi** in the transmitter's
   ExpressLRS Lua script instead.
2. Open `http://10.0.0.1` and upload the firmware file.

**Through the SuperMini.** Use this if WiFi is not available. Tried on a
RadioMaster XR2 (ExpressLRS 3.5.6). Both signal wires are required, including
RX → GPIO 21.

1. Put the receiver in its bootloader: hold its BOOT button, or bridge its boot
   pad to GND, while powering it up.
2. Hold the SuperMini's BOOT button for 3 s or more to enter CRSF passthrough.
   This reboots the SuperMini. Repeat step 1 afterwards, powering up **only the
   receiver**: the SuperMini's boot messages on GPIO 21 confuse a bootloader that
   is already running. For the same reason, don't reset the SuperMini while
   flashing. Normal mode must be off: it only forwards CRSF frames.
3. Flash with the esptool bundled with ExpressLRS
   (`src/python/external/esptool`), using `--passthrough --baud 420000 --before
   no_reset`. The bridge runs at a fixed 420000 baud, and `--passthrough` keeps
   esptool at one baud rate with small blocks. A standard esptool will not work
   with these settings.
4. Power-cycle the receiver, then hold the SuperMini's BOOT button for 3 s again
   to leave passthrough.

If this fails, use a USB serial adapter on the receiver directly.

### Bring-up checklist

1. Power up with the transmitter on. The receiver LED should go solid.
2. OLED, if fitted: the `WIR` line shows a frame rate above 0 Hz.
3. Computer: `backpack-cli listen --decode-crsf` prints `MSP_WAYBEAM_WIRED_CRSF`
   lines. App: the **Receiver link** card appears on the dashboard with a
   negative RSSI.
4. Turn the transmitter off. Channels disappear from the app after 3 s. The
   link card shows LQ 0, and disappears once the receiver stops sending
   statistics (an XR2 sent about 20 in the first 10 s, then almost none).
5. If nothing arrives, run `backpack-cli diag`:

| `wired_crsf` | `wired_rx_frames` | `wired_rx_invalid` | Likely cause |
|---|---|---|---|
| disabled | – | – | Turned off: `backpack-cli wired on` |
| enabled | 0 | 0 | TX wire or power, or the receiver has no link: see its LED |
| enabled | above 0 but frozen | steady | Model Match mismatch (goes silent once linked) |
| enabled | 0 | climbing | Wrong baud rate or serial protocol |
| enabled | climbing | steady | Receiver is heard. LQ 0 means no radio link: check binding phrase and version |

A receiver that blinks twice, pauses and repeats is in **binding mode** and
sends nothing. ExpressLRS enters it after three quick power-ups. Remove its
power for 10 s and reconnect it once. If it comes back, press **Bind** in the
transmitter's ExpressLRS Lua script.

If the board keeps dropping off USB on a phone, try another cable first.
