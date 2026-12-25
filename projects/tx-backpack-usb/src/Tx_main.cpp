#include <Arduino.h>

#if defined(PLATFORM_ESP8266)
  #include <espnow.h>
  #include <ESP8266WiFi.h>
#elif defined(PLATFORM_ESP32)
  #include <esp_now.h>
  #include <esp_wifi.h>
  #include <WiFi.h>
#endif

#include "msp.h"
#include "msptypes.h"
#include "logging.h"
#include "config.h"
#include "common.h"
#include "options.h"
#include "helpers.h"
#include "crc.h"
#include "frame_queue.h"

#include "device.h"
#include "devWIFI.h"
#include "devButton.h"
#include "devLED.h"

#include "wired_crsf.h"
#include "oled_dashboard.h"
#include "passthrough.h"

#if defined(OLED_DASHBOARD) && defined(PLATFORM_ESP32)
  #include <Preferences.h>
#endif

#if defined(MAVLINK_ENABLED)
#include <MAVLink.h>
#endif

/////////// GLOBALS ///////////

uint8_t bindingAddress[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};

const uint8_t version[] = {LATEST_VERSION};

connectionState_e connectionState = starting;
// Assume we are in wifi update mode until we know otherwise
wifi_service_t wifiService = WIFI_SERVICE_UPDATE;
unsigned long rebootTime = 0;

#if defined(USB_SNIFFER) && defined(ARDUINO_USB_CDC_ON_BOOT) && defined(PLATFORM_ESP32) && !defined(USB_SNIFFER_DISABLE_FOR_TEST)
  #define USB_CDC_SNIFFER_ENABLED 1
#endif

#if defined(USB_CDC_SNIFFER_ENABLED) || defined(USB_WIRED_CRSF_ENABLED)
  #define USB_HOST_STREAM_ENABLED 1
  #include "usb_tx_finish.h"
#endif

#if defined(USB_HOST_STREAM_ENABLED)
// A host frame that stalls mid-way for this long is abandoned, so a truncated
// write can't hold the device -> host streams paused.
static constexpr uint32_t HOST_FRAME_STALL_MS = 50;
// USB buffer full for this long: the host is gone or not reading.
static constexpr uint32_t USB_TX_STALL_MS = 250;
static constexpr int USB_TX_MIN_SPACE = 280; // largest frame we send
static uint32_t last_host_rx_ms = 0;
static uint32_t host_in_bytes_total = 0;
#endif

#if defined(PLATFORM_ESP32)
// ESP-NOW outbound counters, reported by MSP_WAYBEAM_DIAG. A climbing fail
// count means the WiFi TX queue is rejecting sends.
static uint32_t espnow_tx_ok       = 0;
static uint32_t espnow_tx_fail     = 0;
static int32_t  espnow_tx_last_err = 0;
#endif

#if defined(PLATFORM_ESP32)
// ESP-NOW RX rate stats for the dashboard (single producer in OnDataRecv,
// single consumer in loop — uint32_t reads/writes are atomic on the C3).
static volatile uint32_t espnow_rx_packet_count = 0;
static volatile uint32_t espnow_last_rx_ms = 0;
static uint32_t espnow_rate_window_start_ms = 0;
static uint32_t espnow_rate_window_count = 0;
static float    espnow_rate_hz = 0.0f;
#endif

#if defined(USB_CDC_SNIFFER_ENABLED)
static constexpr size_t USB_SNIFFER_MAX_FRAME_SIZE = 280;
static constexpr uint8_t USB_SNIFFER_MODE_OFF = 0;
static constexpr uint8_t USB_SNIFFER_MODE_BOUND = 1;
static constexpr uint8_t USB_SNIFFER_MODE_PROMISCUOUS = 2;
static constexpr uint8_t USB_SNIFFER_FLAG_COMPILED = 1 << 0;
static constexpr uint8_t USB_SNIFFER_FLAG_PROMISC_ACTIVE = 1 << 1;

volatile uint8_t sniff_mode = USB_SNIFFER_MODE_OFF;
volatile bool sniff_promiscuous_active = false;

// Frames waiting to go to the host. Filled from the WiFi task (ESP-NOW and
// promiscuous callbacks) and drained by loop(), which is the only place that
// may write to Serial.
static FrameQueue<16, USB_SNIFFER_MAX_FRAME_SIZE> host_queue;
// Replies to host requests. Drained first, so sniffer traffic can't delay or
// evict them.
static FrameQueue<8, MSP_PORT_INBUF_SIZE + 9> reply_queue; // $X> + header(5) + payload + crc
static portMUX_TYPE host_queue_mux = portMUX_INITIALIZER_UNLOCKED;

static void QueueForHost(const uint8_t *data, size_t len)
{
  portENTER_CRITICAL(&host_queue_mux);
  host_queue.push(data, len);
  portEXIT_CRITICAL(&host_queue_mux);
}

static size_t TakeForHost(uint8_t *out, size_t space)
{
  portENTER_CRITICAL(&host_queue_mux);
  size_t len = reply_queue.pop(out, space);
  if (len == 0)
  {
    len = host_queue.pop(out, space);
  }
  portEXIT_CRITICAL(&host_queue_mux);
  return len;
}

static uint8_t crc8_dvb(uint8_t crc, uint8_t b)
{
  static GENERIC_CRC8 crc8_dvb_instance(0xD5);
  return crc8_dvb_instance.calc(crc ^ b);
}

// Build a $X> MSP V2 frame for MSP_WAYBEAM_SNIFFED_CRSF and queue it for the
// host. Payload layout: mac(6) | rssi(1) | channel(1) | crsf_frame[N].
static void QueueSniffedCrsfFrame(const uint8_t *src_mac,
                                  int8_t rssi,
                                  uint8_t channel,
                                  const uint8_t *payload,
                                  size_t payload_len)
{
  size_t inner_size = 8 + payload_len;
  // $X> + flags(1)+function(2)+payloadSize(2) + inner + crc(1)
  size_t total = 3 + 5 + inner_size + 1;
  if (inner_size > 0xFFFF || total > USB_SNIFFER_MAX_FRAME_SIZE)
  {
    return;
  }

  uint8_t buf[USB_SNIFFER_MAX_FRAME_SIZE];
  size_t pos = 0;
  buf[pos++] = '$';
  buf[pos++] = 'X';
  buf[pos++] = '>';

  uint8_t crc = 0;
  uint8_t hdr[5];
  hdr[0] = 0; // flags
  hdr[1] = MSP_WAYBEAM_SNIFFED_CRSF & 0xFF;
  hdr[2] = (MSP_WAYBEAM_SNIFFED_CRSF >> 8) & 0xFF;
  hdr[3] = inner_size & 0xFF;
  hdr[4] = (inner_size >> 8) & 0xFF;
  for (size_t i = 0; i < sizeof(hdr); ++i)
  {
    buf[pos++] = hdr[i];
    crc = crc8_dvb(crc, hdr[i]);
  }

  for (size_t i = 0; i < 6; ++i)
  {
    buf[pos++] = src_mac[i];
    crc = crc8_dvb(crc, src_mac[i]);
  }
  uint8_t rssi_byte = (uint8_t)rssi;
  buf[pos++] = rssi_byte;
  crc = crc8_dvb(crc, rssi_byte);
  buf[pos++] = channel;
  crc = crc8_dvb(crc, channel);
  for (size_t i = 0; i < payload_len; ++i)
  {
    buf[pos++] = payload[i];
    crc = crc8_dvb(crc, payload[i]);
  }
  buf[pos++] = crc;

  QueueForHost(buf, pos);
}

static const uint8_t *FindEspnowPayloadInActionFrame(const uint8_t *frame,
                                                     size_t frame_len,
                                                     size_t *payload_len)
{
  static constexpr uint8_t ESPRESSIF_OUI[3] = {0x18, 0xFE, 0x34};
  static constexpr uint8_t ESP_NOW_VENDOR_TYPE = 0x04;
  static constexpr size_t MAC_HEADER_LEN = 24;

  if (frame_len <= MAC_HEADER_LEN)
  {
    return nullptr;
  }

  uint8_t frame_type = (frame[0] >> 2) & 0x03;
  uint8_t frame_subtype = (frame[0] >> 4) & 0x0F;
  if (frame_type != 0 || frame_subtype != 13)
  {
    return nullptr;
  }

  // ESP-NOW is sent as vendor-specific action frames. Scan for the vendor IE
  // rather than depending on a fixed action-body offset.
  size_t pos = MAC_HEADER_LEN;
  while (pos + 7 <= frame_len)
  {
    if (frame[pos] != 0xDD)
    {
      ++pos;
      continue;
    }

    size_t element_len = frame[pos + 1];
    size_t element_end = pos + 2 + element_len;
    if (element_len < 5 || element_end > frame_len)
    {
      ++pos;
      continue;
    }

    if (memcmp(&frame[pos + 2], ESPRESSIF_OUI, sizeof(ESPRESSIF_OUI)) == 0 &&
        frame[pos + 5] == ESP_NOW_VENDOR_TYPE)
    {
      *payload_len = element_len - 5;
      return &frame[pos + 7]; // OUI(3) + type(1) + version(1)
    }

    // The four random bytes ahead of the real element can look like an element
    // header, so step by one rather than trusting this length.
    ++pos;
  }

  return nullptr;
}

static void OnPromiscuousDataRecv(void *buf, wifi_promiscuous_pkt_type_t type)
{
  if (sniff_mode != USB_SNIFFER_MODE_PROMISCUOUS || type != WIFI_PKT_MGMT)
  {
    return;
  }

  wifi_promiscuous_pkt_t *packet = static_cast<wifi_promiscuous_pkt_t *>(buf);
  size_t frame_len = packet->rx_ctrl.sig_len;
  if (frame_len > 4)
  {
    frame_len -= 4; // sig_len includes FCS; payload buffer does not expose it.
  }

  // 802.11 mgmt frames place the source address at offset 10..15.
  if (frame_len < 16)
  {
    return;
  }

  size_t payload_len = 0;
  const uint8_t *payload = FindEspnowPayloadInActionFrame(packet->payload, frame_len, &payload_len);
  if (payload == nullptr)
  {
    return;
  }

  const uint8_t *src_mac = &packet->payload[10];
  int8_t rssi = packet->rx_ctrl.rssi;
  uint8_t channel = packet->rx_ctrl.channel;

  QueueSniffedCrsfFrame(src_mac, rssi, channel, payload, payload_len);
}

static void ApplySnifferMode(uint8_t requested_mode)
{
  if (requested_mode > USB_SNIFFER_MODE_PROMISCUOUS)
  {
    requested_mode = USB_SNIFFER_MODE_OFF;
  }

  sniff_mode = requested_mode;

  if (requested_mode == USB_SNIFFER_MODE_PROMISCUOUS)
  {
    wifi_promiscuous_filter_t filter;
    filter.filter_mask = WIFI_PROMIS_FILTER_MASK_MGMT;
    esp_wifi_set_promiscuous_filter(&filter);
    esp_wifi_set_promiscuous_rx_cb(OnPromiscuousDataRecv);
    sniff_promiscuous_active = (esp_wifi_set_promiscuous(true) == ESP_OK);
  }
  else
  {
    esp_wifi_set_promiscuous(false);
    sniff_promiscuous_active = false;
  }
}

static void SendSnifferAck();
#endif

bool cacheFull = false;
bool sendCached = false;

device_t *ui_devices[] = {
#ifdef PIN_LED
  &LED_device,
#endif
#ifdef PIN_BUTTON
  &Button_device,
#endif
  &WIFI_device,
};

/////////// CLASS OBJECTS ///////////

MSP msp;
ELRS_EEPROM eeprom;
TxBackpackConfig config;
mspPacket_t cachedVTXPacket;
mspPacket_t cachedHTPacket;
#if defined(MAVLINK_ENABLED)
MAVLink mavlink;
#endif

/////////// FUNCTION DEFS ///////////

void sendMSPViaEspnow(mspPacket_t *packet);
void sendMSPViaWiFiUDP(mspPacket_t *packet);

/////////////////////////////////////

#if defined(PLATFORM_ESP32)
// This seems to need to be global, as per this page,
// otherwise we get errors about invalid peer:
// https://rntlab.com/question/espnow-peer-interface-is-invalid/
esp_now_peer_info_t peerInfo;
esp_now_peer_info_t bindingInfo;
#endif

void RebootIntoWifi(wifi_service_t service = WIFI_SERVICE_UPDATE)
{
  DBGLN("Rebooting into wifi update mode...");
  config.SetStartWiFiOnBoot(true);
#if defined(TARGET_TX_BACKPACK)
  // TODO it might be better to add wifi service to each type of backpack
  config.SetWiFiService(service);
#endif
  config.Commit();
  rebootTime = millis();
}

// Send an MSP packet to the host as one unit. Safe from the WiFi task: with
// the sniffer compiled in it only queues, and loop() does the Serial write.
static void SendMspToHost(mspPacket_t *packet)
{
#if defined(USB_CDC_SNIFFER_ENABLED)
  uint8_t buf[MSP_PORT_INBUF_SIZE + 9];
  size_t len = msp.convertToByteArray(packet, buf);
  if (len > 0)
  {
    portENTER_CRITICAL(&host_queue_mux);
    reply_queue.push(buf, len);
    portEXIT_CRITICAL(&host_queue_mux);
  }
#else
  msp.sendPacket(packet, &Serial);
#endif
}

static bool IsBoundPeer(const uint8_t *mac_addr)
{
  return memcmp(mac_addr, firmwareOptions.uid, 6) == 0;
}

void ProcessMSPPacketFromPeer(mspPacket_t *packet, bool alreadySentToHost)
{
  switch (packet->function) {
    case MSP_ELRS_REQU_VTX_PKT: {
      DBGLN("MSP_ELRS_REQU_VTX_PKT...");
      // request from the vrx-backpack to send cached VTX packet
      if (cacheFull)
      {
        sendCached = true;
      }
      break;
    }
    case MSP_ELRS_BACKPACK_SET_PTR: {
      DBGLN("MSP_ELRS_BACKPACK_SET_PTR...");
      if (!alreadySentToHost)
      {
        SendMspToHost(packet);
      }
      break;
    }
    case MSP_SET_VTX_CONFIG: {
      DBGLN("MSP_SET_VTX_CONFIG...");
      if (!alreadySentToHost)
      {
        SendMspToHost(packet);
      }
      break;
    }
  }
}

// espnow on-receive callback
#if defined(PLATFORM_ESP8266)
void OnDataRecv(uint8_t * mac_addr, uint8_t *data, uint8_t data_len)
#elif defined(PLATFORM_ESP32)
void OnDataRecv(const uint8_t * mac_addr, const uint8_t *data, int data_len)
#endif
{
#if defined(PLATFORM_ESP32)
  // Bump ESP-NOW RX counter for the OLED dashboard (any packet from any peer
  // hitting our STA MAC counts; bound vs. unbound is a separate concern).
  espnow_rx_packet_count++;
  espnow_last_rx_ms = millis();
#endif
  if (!IsBoundPeer(mac_addr))
  {
    blinkLED();
    return;
  }

  bool sent_to_host = false;
#if defined(USB_CDC_SNIFFER_ENABLED)
  // Queue the bound peer's traffic for loop() to write out. Never call
  // Serial.write from this WiFi-task callback: it interleaves with loop()'s
  // own writes and starves its Serial.read on the C3's single core.
  //
  // This also runs in PROMISCUOUS mode, so the host keeps decoding the bound
  // peer's telemetry while OnPromiscuousDataRecv reports every sender
  // (including this one) as MSP_WAYBEAM_SNIFFED_CRSF.
  if (sniff_mode != USB_SNIFFER_MODE_OFF)
  {
    QueueForHost(data, static_cast<size_t>(data_len));
    sent_to_host = true;
  }
#endif
  MSP recv_msp;
  DBGLN("ESP NOW DATA:");
  for(int i = 0; i < data_len; i++)
  {
    if (recv_msp.processReceivedByte(data[i]))
    {
      // Finished processing a complete packet
      ProcessMSPPacketFromPeer(recv_msp.getReceivedPacket(), sent_to_host);
      recv_msp.markPacketReceived();
    }
  }
  blinkLED();
}

void SendVersionResponse()
{
  mspPacket_t out;
  out.reset();
  out.makeResponse();
  out.function = MSP_ELRS_GET_BACKPACK_VERSION;
  for (size_t i = 0 ; i < sizeof(version) ; i++)
  {
    out.addByte(version[i]);
  }
  SendMspToHost(&out);
}

#if defined(USB_CDC_SNIFFER_ENABLED)
static void SendSnifferAck()
{
  mspPacket_t out;
  out.reset();
  out.makeResponse();
  out.function = MSP_WAYBEAM_SNIFFER_CTRL;
  out.addByte(sniff_mode);
  uint8_t flags = USB_SNIFFER_FLAG_COMPILED;
  if (sniff_promiscuous_active)
  {
    flags |= USB_SNIFFER_FLAG_PROMISC_ACTIVE;
  }
  out.addByte(flags);
  SendMspToHost(&out);
}
#endif

#if defined(USB_WIRED_CRSF_ENABLED)
static void SendWiredCrsfState()
{
  mspPacket_t out;
  out.reset();
  out.makeResponse();
  out.function = MSP_WAYBEAM_WIRED_CRSF_CTRL;
  out.addByte(WiredCrsfIsEnabled() ? 1 : 0);
  SendMspToHost(&out);
}
#endif

#if defined(PLATFORM_ESP32)
static void AddU32(mspPacket_t &out, uint32_t v)
{
  for (int shift = 0; shift < 32; shift += 8)
  {
    out.addByte((v >> shift) & 0xFF);
  }
}

// Reply payload, little-endian. Fields are only ever appended:
//   u32 espnow_tx_ok, u32 espnow_tx_fail, i32 espnow_tx_last_err,
//   u8  wired_crsf_enabled (0xFF = not built in),
//   u32 wired_rx_frames, u32 wired_rx_invalid, u32 host_frames_dropped
static void SendDiagResponse()
{
  uint8_t wired_enabled = 0xFF;
  uint32_t wired_frames = 0;
  uint32_t wired_invalid = 0;
  uint32_t dropped = 0;
#if defined(USB_WIRED_CRSF_ENABLED)
  const WiredCrsfStats &wired = WiredCrsfGetStats();
  wired_enabled = WiredCrsfIsEnabled() ? 1 : 0;
  wired_frames = wired.rx_packets;
  wired_invalid = wired.rx_invalid;
  dropped += WiredCrsfDroppedFrames();
#endif
#if defined(USB_CDC_SNIFFER_ENABLED)
  dropped += host_queue.dropped() + reply_queue.dropped();
#endif

  mspPacket_t out;
  out.reset();
  out.makeResponse();
  out.function = MSP_WAYBEAM_DIAG;
  AddU32(out, espnow_tx_ok);
  AddU32(out, espnow_tx_fail);
  AddU32(out, (uint32_t)espnow_tx_last_err);
  out.addByte(wired_enabled);
  AddU32(out, wired_frames);
  AddU32(out, wired_invalid);
  AddU32(out, dropped);
  SendMspToHost(&out);
}
#endif

void HandleConfigMsg(mspPacket_t *packet)
{
  uint8_t key = packet->readByte();
  uint8_t value = packet->readByte();
  switch (key)
  {
    case MSP_ELRS_BACKPACK_CONFIG_TLM_MODE:
      switch (value)
      {
        case BACKPACK_TELEM_MODE_OFF:
          config.SetTelemMode(BACKPACK_TELEM_MODE_OFF);
          config.SetWiFiService(WIFI_SERVICE_UPDATE);
          config.SetStartWiFiOnBoot(false);
          config.Commit();
          break;
        case BACKPACK_TELEM_MODE_ESPNOW:
          config.SetTelemMode(BACKPACK_TELEM_MODE_ESPNOW);
          config.SetWiFiService(WIFI_SERVICE_UPDATE);
          config.SetStartWiFiOnBoot(false);
          config.Commit();
          break;
        case BACKPACK_TELEM_MODE_WIFI:
          config.SetTelemMode(BACKPACK_TELEM_MODE_WIFI);
          config.SetWiFiService(WIFI_SERVICE_MAVLINK_TX);
          config.SetStartWiFiOnBoot(true);
          config.Commit();
          break;
      }
      rebootTime = millis();
      break;
  }
}

void ProcessMSPPacketFromTX(mspPacket_t *packet)
{
  switch (packet->function)
  {
  case MSP_SET_VTX_CONFIG:
    DBGLN("Processing MSP_SET_VTX_CONFIG...");
    cachedVTXPacket = *packet;
    cacheFull = true;
    // transparently forward MSP packets via espnow to any subscribers
    sendMSPViaEspnow(packet);
    break;

  case MSP_ELRS_SET_VRX_BACKPACK_WIFI_MODE:
    DBGLN("Processing MSP_ELRS_SET_VRX_BACKPACK_WIFI_MODE...");
    sendMSPViaEspnow(packet);
    break;

  case MSP_ELRS_SET_TX_BACKPACK_WIFI_MODE:
    DBGLN("Processing MSP_ELRS_SET_TX_BACKPACK_WIFI_MODE...");
    RebootIntoWifi();
    break;

  case MSP_ELRS_GET_BACKPACK_VERSION:
    DBGLN("Processing MSP_ELRS_GET_BACKPACK_VERSION...");
    SendVersionResponse();
    break;

#if defined(USB_CDC_SNIFFER_ENABLED)
  case MSP_WAYBEAM_SNIFFER_CTRL:
    DBGLN("Processing MSP_WAYBEAM_SNIFFER_CTRL...");
    if (packet->payloadSize >= 1)
    {
      ApplySnifferMode(packet->payload[0]);
    }
    SendSnifferAck();
    break;
#endif

#if defined(USB_WIRED_CRSF_ENABLED)
  case MSP_WAYBEAM_INJECT_CRSF:
    // Host -> wire: forward the verbatim CRSF frame onto GPIO21 TX.
    // Validation (length consistency + CRC8 DVB-S2) lives in the module so
    // a malformed host frame can never blast garbage onto the receiver UART.
    WiredCrsfInjectFromHost(packet->payload, packet->payloadSize);
    break;

  case MSP_WAYBEAM_WIRED_CRSF_CTRL:
    // Empty payload queries, [0|1] sets. The reply is the resulting state.
    if (packet->payloadSize >= 1)
    {
      WiredCrsfSetEnabled(packet->payload[0] != 0);
    }
    SendWiredCrsfState();
    break;
#endif

#if defined(PLATFORM_ESP32)
  case MSP_WAYBEAM_DIAG:
    SendDiagResponse();
    break;
#endif

  case MSP_ELRS_BACKPACK_SET_HEAD_TRACKING:
    DBGLN("Processing MSP_ELRS_BACKPACK_SET_HEAD_TRACKING...");
    cachedHTPacket = *packet;
    cacheFull = true;
    sendMSPViaEspnow(packet);
    break;

  case MSP_ELRS_BACKPACK_CRSF_TLM:
    DBGLN("Processing MSP_ELRS_BACKPACK_CRSF_TLM...");
    if (config.GetTelemMode() == BACKPACK_TELEM_MODE_WIFI)
    {
      sendMSPViaWiFiUDP(packet);
    }
    if (config.GetTelemMode() != BACKPACK_TELEM_MODE_OFF)
    {
      sendMSPViaEspnow(packet);
    }
    break;

  case MSP_ELRS_BACKPACK_CONFIG:
    DBGLN("Processing MSP_ELRS_BACKPACK_CONFIG...");
    HandleConfigMsg(packet);
    break;

  case MSP_ELRS_BIND:
    if (packet->payloadSize < 6)
    {
      break;
    }
    DBG("MSP_ELRS_BIND = ");
    for (int i = 0; i < 6; i++)
    {
      DBG("%x", packet->payload[i]); // Debug prints
      DBG(",");
    }
    DBG(""); // Extra line for serial output readability

    // If the BIND address is different to our current one,
    // then we save it and reboot so it can take effect
    if (memcmp(packet->payload, config.GetGroupAddress(), 6) != 0)
    {
      config.SetGroupAddress(packet->payload);
      config.Commit();
      rebootTime = millis(); // restart to set SetSoftMACAddress
      return;
    }
    sendMSPViaEspnow(packet);
    break;

  default:
    // transparently forward MSP packets via espnow to any subscribers
    sendMSPViaEspnow(packet);
    break;
  }
}

void sendMSPViaEspnow(mspPacket_t *packet)
{
  uint8_t packetSize = msp.getTotalPacketSize(packet);
  uint8_t nowDataOutput[packetSize];

  uint8_t result = msp.convertToByteArray(packet, nowDataOutput);

  if (!result)
  {
    // packet could not be converted to array, bail out
    return;
  }

  int err;
  if (packet->function == MSP_ELRS_BIND)
  {
    err = esp_now_send(bindingAddress, (uint8_t *) &nowDataOutput, packetSize); // Send Bind packet with the broadcast address
  }
  else
  {
    err = esp_now_send(firmwareOptions.uid, (uint8_t *) &nowDataOutput, packetSize);
  }
#if defined(PLATFORM_ESP32)
  if (err == ESP_OK)
  {
    espnow_tx_ok++;
  }
  else
  {
    espnow_tx_fail++;
    espnow_tx_last_err = err;
  }
#else
  (void)err;
#endif

  blinkLED();
}

void sendMSPViaWiFiUDP(mspPacket_t *packet)
{
  uint8_t packetSize = msp.getTotalPacketSize(packet);
  uint8_t dataOutput[packetSize];

  uint8_t result = msp.convertToByteArray(packet, dataOutput);
  if (!result)
  {
    return;
  }

  SendTxBackpackTelemetryViaUDP(dataOutput, packetSize);
}

void SendCachedMSP()
{
  if (!cacheFull)
  {
    // nothing to send
    return;
  }

  if (cachedVTXPacket.type != MSP_PACKET_UNKNOWN)
  {
    sendMSPViaEspnow(&cachedVTXPacket);
  }
  if (cachedHTPacket.type != MSP_PACKET_UNKNOWN)
  {
    sendMSPViaEspnow(&cachedHTPacket);
  }
}

void SetSoftMACAddress()
{
  static const uint8_t zero_mac[6] = {0};
  const uint8_t *override_addr = config.GetGroupAddress();
  if (memcmp(override_addr, zero_mac, 6) != 0)
  {
    // MSP_ELRS_BIND has set an explicit runtime override (non-zero saved
    // address). Prefer it over the compile-time MY_BINDING_PHRASE so
    // host-driven rebind actually takes effect after reboot. To reset to
    // the compile-time default, send MSP_ELRS_BIND with an all-zero MAC.
    memcpy(firmwareOptions.uid, override_addr, 6);
  }
  else if (!firmwareOptions.hasUID)
  {
    // No compile-time UID and no runtime override → fall back to the
    // saved (zero) group address. Same behaviour as before for blank
    // builds.
    memcpy(firmwareOptions.uid, override_addr, 6);
  }
  // else: keep firmwareOptions.uid populated from the compile-time default
  // (MY_BINDING_PHRASE hash from options.json).
  DBG("EEPROM MAC = ");
  for (int i = 0; i < 6; i++)
  {
    DBG("%x", firmwareOptions.uid[i]); // Debug prints
    DBG(",");
  }
  DBGLN(""); // Extra line for serial output readability

  // MAC address can only be set with unicast, so first byte must be even, not odd
  firmwareOptions.uid[0] = firmwareOptions.uid[0] & ~0x01;

  WiFi.mode(WIFI_STA);
  #if defined(PLATFORM_ESP8266)
    WiFi.setOutputPower(20.5);
  #elif defined(PLATFORM_ESP32)
    WiFi.setTxPower(WIFI_POWER_19_5dBm);
    esp_wifi_set_protocol(WIFI_IF_STA, WIFI_PROTOCOL_11B | WIFI_PROTOCOL_11G | WIFI_PROTOCOL_11N | WIFI_PROTOCOL_LR);
  #endif
  WiFi.begin("network-name", "pass-to-network", 1);
  WiFi.disconnect();

  // Soft-set the MAC address to the passphrase UID for binding
  #if defined(PLATFORM_ESP8266)
    wifi_set_macaddr(STATION_IF, firmwareOptions.uid);
  #elif defined(PLATFORM_ESP32)
    esp_wifi_set_mac(WIFI_IF_STA, firmwareOptions.uid);
  #endif
}

#if defined(PLATFORM_ESP8266)
// Called from core's user_rf_pre_init() function (which is called by SDK) before setup()
RF_PRE_INIT()
{
    // Set whether the chip will do RF calibration or not when power up.
    // I believe the Arduino core fakes this (byte 114 of phy_init_data.bin)
    // to be 1, but the TX power calibration can pull over 300mA which can
    // lock up receivers built with a underspeced LDO (such as the EP2 "SDG")
    // Option 2 is just VDD33 measurement
    #if defined(RF_CAL_MODE)
    system_phy_set_powerup_option(RF_CAL_MODE);
    #else
    system_phy_set_powerup_option(2);
    #endif
}
#endif

void setup()
{
#ifdef DEBUG_LOG
  LOGGING_UART.begin(115200);
  LOGGING_UART.setDebugOutput(true);
#endif
  Serial.setRxBufferSize(4096);
#if defined(USB_HOST_STREAM_ENABLED)
  // The 256-byte default is smaller than the largest sniffed frame.
  Serial.setTxBufferSize(USB_TX_BUFFER_SIZE);
#endif
  Serial.begin(460800);
#if defined(USB_CDC_SNIFFER_ENABLED)
  // HWCDC: drop sniffer bytes on overflow instead of blocking the main loop.
  // Keeping MSP injection responsive matters more than full sniffer fidelity.
  Serial.setTxTimeoutMs(0);
#endif

  options_init();

  eeprom.Begin();
  config.SetStorageProvider(&eeprom);
  config.Load();

  devicesInit(ui_devices, ARRAY_SIZE(ui_devices));

#if defined(USB_CRSF_PASSTHROUGH_ENABLED)
  // Early branch: if NVS says we booted into CRSF passthrough, take over
  // before ESP-NOW / sniffer / wired-CRSF / OLED-dashboard init. The
  // passthrough loop owns Serial + UART1 + button polling for the rest
  // of this boot. Only way out is the ≥3 s BOOT gesture (toggles NVS
  // and reboots) or power-cycle.
  if (CrsfPassthroughEnabled())
  {
    devicesStart();
    if (connectionState == starting)
    {
      connectionState = running;
    }
    runPassthroughForever();
    // unreachable
  }
#endif

  #ifdef DEBUG_ELRS_WIFI
    config.SetStartWiFiOnBoot(true);
  #endif


  if (config.GetStartWiFiOnBoot())
  {
    wifiService = config.GetWiFiService();
    if (wifiService == WIFI_SERVICE_UPDATE)
    {
      config.SetStartWiFiOnBoot(false);
      config.Commit();
    }
    connectionState = wifiUpdate;
    devicesTriggerEvent();
  }
  else
  {
    SetSoftMACAddress();

    if (esp_now_init() != 0)
    {
      DBGLN("Error initializing ESP-NOW");
      rebootTime = millis();
    }

    #if defined(PLATFORM_ESP8266)
      esp_now_set_self_role(ESP_NOW_ROLE_COMBO);
      esp_now_add_peer(firmwareOptions.uid, ESP_NOW_ROLE_COMBO, 1, NULL, 0);
    #elif defined(PLATFORM_ESP32)
      memcpy(peerInfo.peer_addr, firmwareOptions.uid, 6);
      peerInfo.channel = 0;
      peerInfo.encrypt = false;
      if (esp_now_add_peer(&peerInfo) != ESP_OK)
      {
        DBGLN("ESP-NOW failed to add peer");
        return;
      }
      memcpy(bindingInfo.peer_addr, bindingAddress, 6);
      bindingInfo.channel = 0;
      bindingInfo.encrypt = false;
      if (esp_now_add_peer(&bindingInfo) != ESP_OK)
      {
        DBGLN("ESP-NOW failed to add binding peer");
        return;
      }
    #endif

    esp_now_register_recv_cb(OnDataRecv);
  }

  devicesStart();
  if (connectionState == starting)
  {
    connectionState = running;
  }

#if defined(USB_WIRED_CRSF_ENABLED)
  WiredCrsfInit();
#endif

#if defined(OLED_DASHBOARD_ENABLED)
  // OLED layout selector: read saved `oled_dual` from NVS. Toggle is a
  // post-boot long-press on the BOOT button (handled in devButton.cpp's
  // OnLongPress). GPIO 9 is a strap pin on the C3, so a "hold during
  // plug" toggle would put the chip in ROM download mode instead of
  // running the firmware — avoid that path.
  bool oled_dual = false;
  {
    Preferences prefs;
    if (prefs.begin("waybeam_bp", /*read-only=*/true))
    {
      oled_dual = prefs.getBool("oled_dual", false);
      prefs.end();
    }
  }
  OledDashboardInit(oled_dual);
#endif

  DBGLN("Setup completed");
}

void loop()
{
  uint32_t now = millis();

  devicesUpdate(now);

  #if defined(PLATFORM_ESP8266) || defined(PLATFORM_ESP32)
    // If the reboot time is set and the current time is past the reboot time then reboot.
    if (rebootTime != 0 && now > rebootTime) {
      ESP.restart();
    }
  #endif

  if (Serial.available())
  {
    uint8_t c = Serial.read();
#if defined(USB_HOST_STREAM_ENABLED)
    last_host_rx_ms = millis();
    host_in_bytes_total++;
#endif

    // Try to parse MSP packets from the TX
    if (msp.processReceivedByte(c))
    {
      // Finished processing a complete packet
      ProcessMSPPacketFromTX(msp.getReceivedPacket());
      msp.markPacketReceived();
    }

  #if defined(MAVLINK_ENABLED)
    // Try to parse MAVLink packets from the TX
    mavlink.ProcessMAVLinkFromTX(c);
  #endif
  }

  if (cacheFull && sendCached)
  {
    SendCachedMSP();
    sendCached = false;
  }

#if defined(USB_HOST_STREAM_ENABLED)
  // Hold device -> host writes only while a host frame is part-way in. This
  // used to be a 500 ms timer after any host byte, which never expired under
  // continuous head-tracking and silenced both streams below.
  uint32_t now_ms = millis();
  if (msp.frameInProgress() && Serial.available() == 0 &&
      (now_ms - last_host_rx_ms) >= HOST_FRAME_STALL_MS)
  {
    msp.markPacketReceived(); // back to idle
  }
  bool host_in_frame = msp.frameInProgress();

  // Frames are only written when they fit, but after an unplug HWCDC may need
  // a write() or flush() to restart its transmit interrupt. Without this a full
  // buffer would stay full after replugging. With a 0 ms TX timeout, flush()
  // discards the stale bytes and lets the next write restart it.
  static uint32_t last_usb_space_ms = 0;
  if (Serial.availableForWrite() >= USB_TX_MIN_SPACE)
  {
    last_usb_space_ms = now_ms;
  }
  else if ((now_ms - last_usb_space_ms) >= USB_TX_STALL_MS)
  {
    Serial.flush();
    last_usb_space_ms = now_ms;
  }
  bool usb_wrote = false;
#endif

#if defined(USB_CDC_SNIFFER_ENABLED)
  // One frame per loop() pass. If the USB buffer is full the frame stays
  // queued, and the queue drops its oldest entries if that lasts.
  if (!host_in_frame)
  {
    static uint8_t host_out[USB_SNIFFER_MAX_FRAME_SIZE];
    size_t len = TakeForHost(host_out, Serial.availableForWrite());
    if (len > 0)
    {
      Serial.write(host_out, len);
      usb_wrote = true;
    }
  }
#endif

#if defined(USB_WIRED_CRSF_ENABLED)
  // Pump the UART1 RX buffer, validate frames and queue them.
  WiredCrsfPoll();

  if (!host_in_frame)
  {
    static uint8_t wired_out[WIRED_CRSF_MSP_MAX_BYTES];
    size_t len = WiredCrsfTakeQueued(wired_out, Serial.availableForWrite());
    if (len > 0)
    {
      Serial.write(wired_out, len);
      usb_wrote = true;
    }
  }
#endif

#if defined(USB_HOST_STREAM_ENABLED)
  UsbTxFinish(now_ms, usb_wrote);
#endif

#if defined(PLATFORM_ESP32)
  // Update ESP-NOW rolling 1 s rate (read-side only — counter increments
  // happen in OnDataRecv). Decay to 0 after 2 s of silence.
  {
    uint32_t pcnt = espnow_rx_packet_count;
    uint32_t elapsed = millis() - espnow_rate_window_start_ms;
    if (elapsed >= 1000) {
      uint32_t delta = pcnt - espnow_rate_window_count;
      espnow_rate_hz = (float)delta * 1000.0f / (float)elapsed;
      espnow_rate_window_count = pcnt;
      espnow_rate_window_start_ms = millis();
    }
    if ((millis() - espnow_last_rx_ms) > 2000) {
      espnow_rate_hz = 0.0f;
    }
  }
#endif

#if defined(OLED_DASHBOARD_ENABLED)
  {
    OledLinkStats s = {};
    s.espnow_rx_packets = espnow_rx_packet_count;
    s.espnow_last_rx_ms = espnow_last_rx_ms;
    s.espnow_rx_rate_hz = espnow_rate_hz;
  #if defined(USB_CDC_SNIFFER_ENABLED)
    s.sniff_mode           = sniff_mode;
    s.sniff_promisc_active = sniff_promiscuous_active;
  #endif
  #if defined(USB_HOST_STREAM_ENABLED)
    s.host_in_bytes  = host_in_bytes_total;
  #endif
    s.host_out_bytes = 0; // not tracked yet
    s.peer_mac       = firmwareOptions.uid;
  #if defined(PLATFORM_ESP32)
    {
      uint8_t pri = 0;
      wifi_second_chan_t sec;
      esp_wifi_get_channel(&pri, &sec);
      s.primary_channel = pri;
    }
  #endif
    OledDashboardLoop(millis(), s);
  }
#endif
}
