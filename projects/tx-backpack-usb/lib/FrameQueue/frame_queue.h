#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

// Fixed-size FIFO of whole frames for device -> host USB traffic.
//
// Overflow drops the oldest frame. A frame pushed with a non-zero `tag`
// overwrites a queued frame carrying the same tag, for data where only the
// newest value matters (RC channels).
//
// Not thread-safe: callers that push from the WiFi task hold a portMUX.
template <size_t DEPTH, size_t MAX_LEN>
class FrameQueue
{
public:
  bool push(const uint8_t *data, size_t len, uint8_t tag = 0)
  {
    if (len == 0 || len > MAX_LEN)
    {
      ++m_dropped;
      return false;
    }
    if (tag != 0)
    {
      for (size_t i = 0; i < m_count; ++i)
      {
        Entry &e = m_entries[(m_head + i) % DEPTH];
        if (e.tag == tag)
        {
          store(e, data, len, tag);
          return true;
        }
      }
    }
    if (m_count == DEPTH)
    {
      m_head = (m_head + 1) % DEPTH;
      --m_count;
      ++m_dropped;
    }
    store(m_entries[(m_head + m_count) % DEPTH], data, len, tag);
    ++m_count;
    return true;
  }

  // Pops the oldest frame if it fits in `space` bytes. A frame that does not
  // fit stays queued so it can be retried once the USB buffer drains.
  // Returns the frame length, or 0 if nothing was popped.
  size_t pop(uint8_t *out, size_t space)
  {
    if (m_count == 0 || m_entries[m_head].len > space)
    {
      return 0;
    }
    size_t len = m_entries[m_head].len;
    memcpy(out, m_entries[m_head].data, len);
    m_head = (m_head + 1) % DEPTH;
    --m_count;
    return len;
  }

  void clear() { m_head = m_count = 0; }
  size_t count() const { return m_count; }
  uint32_t dropped() const { return m_dropped; }

private:
  struct Entry
  {
    uint16_t len;
    uint8_t tag;
    uint8_t data[MAX_LEN];
  };

  static void store(Entry &e, const uint8_t *data, size_t len, uint8_t tag)
  {
    e.len = (uint16_t)len;
    e.tag = tag;
    memcpy(e.data, data, len);
  }

  Entry m_entries[DEPTH];
  size_t m_head = 0;
  size_t m_count = 0;
  uint32_t m_dropped = 0;
};
