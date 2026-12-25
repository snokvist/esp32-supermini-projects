#pragma once

#include <Arduino.h>
#include "hal/usb_serial_jtag_ll.h"

#define USB_TX_BUFFER_SIZE 2048
// USB buffer full for this long: the host is gone or not reading.
static constexpr uint32_t USB_TX_STALL_MS = 250;

// The host holds back received data until a USB packet shorter than 64 bytes
// arrives. HWCDC doesn't send one when a write ends on a full packet, so the
// last 64 bytes stay invisible until the next write. Call this on every pass of
// the loop that owns Serial: once writing pauses, it sends an empty packet.
inline void UsbTxFinish(uint32_t now_ms, bool wrote)
{
  static bool pending = false;
  static uint32_t last_write_ms = 0;
  if (wrote)
  {
    pending = true;
    last_write_ms = now_ms;
  }
  else if (pending && (now_ms - last_write_ms) >= 2 && usb_serial_jtag_ll_txfifo_writable())
  {
    usb_serial_jtag_ll_txfifo_flush();
    // Also restarts the transmit interrupt, as write() does, in case data is
    // still in HWCDC's buffer. Repeat until that is empty.
    usb_serial_jtag_ll_ena_intr_mask(USB_SERIAL_JTAG_INTR_SERIAL_IN_EMPTY);
    pending = Serial.availableForWrite() < USB_TX_BUFFER_SIZE;
    last_write_ms = now_ms;
  }
}
