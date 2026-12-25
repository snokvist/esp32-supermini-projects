#pragma once
// Minimal stand-in so lib/MSP and lib/CRC build on the host.
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define PROGMEM
#define ICACHE_RAM_ATTR

struct Stream
{
  virtual ~Stream() {}
  virtual size_t write(uint8_t) { return 1; }
  virtual int available() { return 0; }
  virtual int read() { return -1; }
};

inline uint32_t millis() { return 0; }
