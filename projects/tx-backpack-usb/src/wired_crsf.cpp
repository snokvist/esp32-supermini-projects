#include "wired_crsf.h"

#if defined(USB_WIRED_CRSF_ENABLED)

#include <Arduino.h>
#include <Preferences.h>
#include <string.h>
#include "msptypes.h"
#include "crc.h"
#include "frame_queue.h"

// CRSF wire constants
static constexpr uint8_t CRSF_ADDR_FC          = 0xC8;
static constexpr uint8_t CRSF_TYPE_RC_PACKED   = 0x16;
static constexpr uint8_t CRSF_RC_PACKED_LEN    = 24; // type + 22 + crc
static constexpr uint8_t CRSF_MAX_FRAME_LEN    = 64;
static constexpr size_t  CRSF_MAX_PACKET       = CRSF_MAX_FRAME_LEN + 2; // addr+len prefix
static constexpr size_t  WIRED_RX_BYTES_PER_POLL = 256;

// Wrapped MSP V2 buffer: 3 (header) + 5 (flags+func+size) + payload + 1 (crc)
static constexpr size_t  WIRED_MSP_MAX_FRAME  = 3 + 5 + CRSF_MAX_PACKET + 1;

static HardwareSerial gWiredUart(1);
static bool gReady = false;

// Sliding-window parser. RX bytes accumulate here; we try to extract a
// valid frame from the head, and on CRC fail drop one byte and retry —
// far more resilient than the per-byte FSM that throws away the entire
// in-flight frame on any CRC mismatch (causing 50–250 Hz to collapse to
// a few Hz under sustained drift).
static constexpr size_t WIRED_RX_BUF = CRSF_MAX_PACKET * 2 + 4;
static uint8_t  gRxBuf[WIRED_RX_BUF];
static size_t   gRxLen = 0;

// Wrapped MSP frames waiting for the main-loop drainer. RC frames share one
// slot (newest wins) so a fast link can't push out link statistics.
static constexpr uint8_t TAG_RC = 1;
static FrameQueue<8, WIRED_MSP_MAX_FRAME> gQueue;

// Stats
static WiredCrsfStats gStats = {};

// Rate window (1 s)
static uint32_t gRateWindowStartMs = 0;
static uint32_t gRateWindowCount = 0;

// Runtime enable, persisted in NVS. Default on.
static bool gEnabled = true;
static constexpr const char *kPrefsNs  = "waybeam_bp";
static constexpr const char *kPrefsKey = "wired_en";

// CRC8 DVB-S2 (poly 0xD5) — same polynomial as the canonical CRSF impl.
// Local instance keeps this module self-contained; runtime-built table is
// byte-identical to the canonical PROGMEM table for poly 0xD5.
static GENERIC_CRC8 gCrsfCrc(0xD5);

static uint8_t crsf_crc(const uint8_t *p, size_t n)
{
  return gCrsfCrc.calc(p, (uint8_t)n, 0);
}

static void DecodeRcChannels(const uint8_t *payload22)
{
  uint32_t bits = 0;
  uint8_t  nbits = 0;
  uint8_t  idx = 0;
  for (uint8_t ch = 0; ch < 16; ++ch)
  {
    while (nbits < 11)
    {
      if (idx >= 22) return;
      bits |= (uint32_t)payload22[idx++] << nbits;
      nbits += 8;
    }
    gStats.last_rx_channels[ch] = (uint16_t)(bits & 0x07FFu);
    bits >>= 11;
    nbits -= 11;
  }
  gStats.channels_valid = true;
}

// Build $X> MSP V2 frame wrapping the verbatim CRSF bytes.
static size_t BuildMspWrap(uint16_t function,
                           const uint8_t *crsf, size_t crsf_len,
                           uint8_t *out, size_t out_max)
{
  size_t inner = crsf_len;
  size_t total = 3 + 5 + inner + 1;
  if (inner > 0xFFFF || total > out_max)
  {
    return 0;
  }

  size_t pos = 0;
  out[pos++] = '$';
  out[pos++] = 'X';
  out[pos++] = '>';

  uint8_t hdr[5];
  hdr[0] = 0; // flags
  hdr[1] = function & 0xFF;
  hdr[2] = (function >> 8) & 0xFF;
  hdr[3] = inner & 0xFF;
  hdr[4] = (inner >> 8) & 0xFF;

  memcpy(&out[pos], hdr, sizeof(hdr));
  pos += sizeof(hdr);
  memcpy(&out[pos], crsf, crsf_len);
  pos += crsf_len;

  uint8_t crc = gCrsfCrc.calc(hdr, sizeof(hdr), 0);
  crc = gCrsfCrc.calc(crsf, (uint8_t)crsf_len, crc);
  out[pos++] = crc;
  return pos;
}

static void QueueWrapped(const uint8_t *crsf, size_t crsf_len, uint8_t tag)
{
  uint8_t buf[WIRED_MSP_MAX_FRAME];
  size_t built = BuildMspWrap(MSP_WAYBEAM_WIRED_CRSF, crsf, crsf_len,
                              buf, sizeof(buf));
  gQueue.push(buf, built, tag);
}

// Frame: [addr, len, type, payload..., crc]. Already-validated frames
// only — caller has confirmed CRC over [type..end-1].
static void EmitValidFrame(const uint8_t *frame, uint8_t frame_size)
{
  uint8_t length = frame[1];
  uint8_t type   = frame[2];

  gStats.rx_packets++;
  gStats.last_rx_ms = millis();
  gStats.last_rx_type = type;
  gRateWindowCount++;

  if (type == CRSF_TYPE_RC_PACKED && length == CRSF_RC_PACKED_LEN)
  {
    DecodeRcChannels(&frame[3]);
  }

  // Forward verbatim regardless of type (per requirement: forward all).
  QueueWrapped(frame, frame_size, type == CRSF_TYPE_RC_PACKED ? TAG_RC : 0);
}

static inline bool IsCrsfAddr(uint8_t a)
{
  // Common CRSF destinations. Permissive to allow vendor extensions while
  // still rejecting random byte alignment quickly.
  return a == 0xC8 || a == 0xEA || a == 0xEC || a == 0xEE;
}

// Scan from the head of gRxBuf for a valid frame. On CRC mismatch slide
// the window by one byte and retry (this is the part that recovers from
// a desync without dropping an entire frame's worth of bytes).
static void TryParse()
{
  while (gRxLen >= 4)
  {
    if (!IsCrsfAddr(gRxBuf[0]))
    {
      memmove(gRxBuf, gRxBuf + 1, --gRxLen);
      continue;
    }
    uint8_t length = gRxBuf[1];
    if (length < 2 || length > CRSF_MAX_FRAME_LEN)
    {
      memmove(gRxBuf, gRxBuf + 1, --gRxLen);
      gStats.rx_invalid++;
      continue;
    }
    size_t total = (size_t)length + 2;
    if (gRxLen < total)
    {
      // Need more bytes — head looks plausible, wait for poll to fill.
      return;
    }
    uint8_t expected = crsf_crc(&gRxBuf[2], (uint8_t)(length - 1));
    uint8_t got      = gRxBuf[1 + length];
    if (expected == got)
    {
      EmitValidFrame(gRxBuf, (uint8_t)total);
      memmove(gRxBuf, gRxBuf + total, gRxLen - total);
      gRxLen -= total;
    }
    else
    {
      // Likely false-positive sync. Slide one byte; the real frame
      // start is probably nearby.
      memmove(gRxBuf, gRxBuf + 1, --gRxLen);
      gStats.rx_invalid++;
    }
  }
}

static void OpenUart()
{
  gRxLen = 0;
  gQueue.clear();
  memset(&gStats, 0, sizeof(gStats));
  gRateWindowStartMs = millis();
  gRateWindowCount = 0;
  gWiredUart.setRxBufferSize(512);
  gWiredUart.begin(USB_WIRED_CRSF_BAUD, SERIAL_8N1,
                   USB_WIRED_CRSF_RX_PIN, USB_WIRED_CRSF_TX_PIN);
  gReady = true;
}

void WiredCrsfInit()
{
  Preferences prefs;
  if (prefs.begin(kPrefsNs, /*read-only=*/true))
  {
    gEnabled = prefs.getBool(kPrefsKey, true);
    prefs.end();
  }
  if (gEnabled)
  {
    OpenUart();
  }
}

void WiredCrsfSetEnabled(bool enabled)
{
  if (enabled == gEnabled) return;
  gEnabled = enabled;

  Preferences prefs;
  if (prefs.begin(kPrefsNs, /*read-only=*/false))
  {
    prefs.putBool(kPrefsKey, enabled);
    prefs.end();
  }

  if (enabled)
  {
    OpenUart();
  }
  else
  {
    // Detach the UART itself so its RX interrupt stops too.
    gReady = false;
    gWiredUart.end();
    gRxLen = 0;
    gQueue.clear();
    memset(&gStats, 0, sizeof(gStats));
  }
}

bool WiredCrsfIsEnabled()
{
  return gEnabled;
}

void WiredCrsfPoll()
{
  if (!gReady) return;

  size_t budget = WIRED_RX_BYTES_PER_POLL;
  while (budget-- > 0 && gWiredUart.available() > 0)
  {
    if (gRxLen >= sizeof(gRxBuf))
    {
      // Always frees space: the buffer holds more than one maximum-size
      // frame, so TryParse() can either emit or slide past the head.
      TryParse();
    }
    int b = gWiredUart.read();
    if (b < 0) break;
    gRxBuf[gRxLen++] = (uint8_t)b;
  }
  TryParse();

  // Update rolling 1 s rate
  uint32_t now = millis();
  uint32_t elapsed = now - gRateWindowStartMs;
  if (elapsed >= 1000)
  {
    gStats.rx_rate_hz = (float)gRateWindowCount * 1000.0f / (float)elapsed;
    gRateWindowStartMs = now;
    gRateWindowCount = 0;
  }
  // Decay rate to 0 if no traffic for 2 s
  if ((now - gStats.last_rx_ms) > 2000)
  {
    gStats.rx_rate_hz = 0.0f;
    gStats.channels_valid = false;
  }
}

size_t WiredCrsfTakeQueued(uint8_t *out, size_t space)
{
  return gQueue.pop(out, space);
}

uint32_t WiredCrsfDroppedFrames()
{
  return gQueue.dropped();
}

void WiredCrsfInjectFromHost(const uint8_t *crsf_frame, size_t len)
{
  if (!gReady) return;
  if (len < 4 || len > CRSF_MAX_PACKET)
  {
    gStats.tx_dropped++;
    return;
  }
  // Validate CRSF length consistency: bytes are [addr, len, ...]
  uint8_t inner_len = crsf_frame[1];
  if (inner_len < 2 || (size_t)(inner_len + 2) != len)
  {
    gStats.tx_dropped++;
    return;
  }
  // Re-validate CRC so we don't blast a malformed frame onto the wire.
  uint8_t expected = crsf_crc(&crsf_frame[2], (size_t)(inner_len - 1));
  uint8_t got      = crsf_frame[1 + inner_len];
  if (expected != got)
  {
    gStats.tx_dropped++;
    return;
  }
  size_t written = gWiredUart.write(crsf_frame, len);
  if (written != len)
  {
    gStats.tx_dropped++;
    return;
  }
  gStats.tx_packets++;
  gStats.last_tx_ms = millis();
}

const WiredCrsfStats &WiredCrsfGetStats()
{
  return gStats;
}

#endif // USB_WIRED_CRSF_ENABLED
