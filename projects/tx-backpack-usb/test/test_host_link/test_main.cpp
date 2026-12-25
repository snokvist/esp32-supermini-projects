// Host tests for the MSP parser and the device -> host frame queue.
#include <unity.h>

#include <vector>

#include "frame_queue.h"
#include "msp.h"

uint8_t crc8_dvb_s2(uint8_t crc, unsigned char a); // lib/MSP/msp.cpp

void setUp() {}
void tearDown() {}

static std::vector<uint8_t> frame(uint16_t function, uint16_t len, uint8_t fill = 0x41)
{
  std::vector<uint8_t> f = {'$', 'X', '<', 0,
                            (uint8_t)function, (uint8_t)(function >> 8),
                            (uint8_t)len, (uint8_t)(len >> 8)};
  f.insert(f.end(), len, fill);
  uint8_t crc = 0;
  for (size_t i = 3; i < f.size(); ++i) crc = crc8_dvb_s2(crc, f[i]);
  f.push_back(crc);
  return f;
}

static int feed(MSP &msp, const std::vector<uint8_t> &bytes)
{
  int complete = 0;
  for (uint8_t b : bytes)
  {
    if (msp.processReceivedByte(b))
    {
      ++complete;
      msp.markPacketReceived();
    }
  }
  return complete;
}

static void test_accepts_largest_payload()
{
  MSP msp;
  TEST_ASSERT_EQUAL(1, feed(msp, frame(0x45, MSP_PORT_INBUF_SIZE)));
}

static void test_rejects_oversize_payload_and_recovers()
{
  for (int len : {MSP_PORT_INBUF_SIZE + 1, 240, 0xFFFF})
  {
    MSP msp;
    TEST_ASSERT_EQUAL(0, feed(msp, frame(0x11, (uint16_t)len)));
    TEST_ASSERT_FALSE(msp.frameInProgress());
    TEST_ASSERT_EQUAL(1, feed(msp, frame(0x10, 0)));
  }
}

static void test_frame_in_progress()
{
  MSP msp;
  std::vector<uint8_t> f = frame(0x0383, 6);
  TEST_ASSERT_FALSE(msp.frameInProgress());
  msp.processReceivedByte(f[0]);
  TEST_ASSERT_TRUE(msp.frameInProgress());
  for (size_t i = 1; i < f.size(); ++i) msp.processReceivedByte(f[i]);
  msp.markPacketReceived();
  TEST_ASSERT_FALSE(msp.frameInProgress());
}

static void test_add_byte_is_bounded()
{
  mspPacket_t p;
  p.reset();
  for (int i = 0; i < 300; ++i) p.addByte(1);
  TEST_ASSERT_EQUAL(MSP_PORT_INBUF_SIZE, p.payloadSize);
}

static void test_queue_is_fifo_and_drops_oldest()
{
  FrameQueue<3, 4> q;
  uint8_t out[4];
  for (uint8_t i = 1; i <= 4; ++i) q.push(&i, 1);
  TEST_ASSERT_EQUAL(3, q.count());
  TEST_ASSERT_EQUAL(1, q.dropped());
  for (uint8_t want = 2; want <= 4; ++want)
  {
    TEST_ASSERT_EQUAL(1, q.pop(out, sizeof(out)));
    TEST_ASSERT_EQUAL(want, out[0]);
  }
  TEST_ASSERT_EQUAL(0, q.pop(out, sizeof(out)));
}

static void test_queue_keeps_frame_until_it_fits()
{
  FrameQueue<2, 4> q;
  const uint8_t f[4] = {1, 2, 3, 4};
  uint8_t out[4];
  q.push(f, 4);
  TEST_ASSERT_EQUAL(0, q.pop(out, 3));
  TEST_ASSERT_EQUAL(4, q.pop(out, 4));
  TEST_ASSERT_EQUAL_UINT8_ARRAY(f, out, 4);
}

static void test_queue_rejects_bad_lengths()
{
  FrameQueue<2, 4> q;
  const uint8_t f[5] = {};
  TEST_ASSERT_FALSE(q.push(f, 0));
  TEST_ASSERT_FALSE(q.push(f, 5));
  TEST_ASSERT_EQUAL(0, q.count());
}

static void test_tagged_frame_replaces_in_place()
{
  FrameQueue<3, 4> q;
  const uint8_t rc1 = 10, link = 20, rc2 = 11;
  uint8_t out[4];
  q.push(&rc1, 1, 1);
  q.push(&link, 1);
  q.push(&rc2, 1, 1);
  TEST_ASSERT_EQUAL(2, q.count());
  q.pop(out, 4);
  TEST_ASSERT_EQUAL(rc2, out[0]);
  q.pop(out, 4);
  TEST_ASSERT_EQUAL(link, out[0]);
  TEST_ASSERT_EQUAL(0, q.dropped());
}

int main()
{
  UNITY_BEGIN();
  RUN_TEST(test_accepts_largest_payload);
  RUN_TEST(test_rejects_oversize_payload_and_recovers);
  RUN_TEST(test_frame_in_progress);
  RUN_TEST(test_add_byte_is_bounded);
  RUN_TEST(test_queue_is_fifo_and_drops_oldest);
  RUN_TEST(test_queue_keeps_frame_until_it_fits);
  RUN_TEST(test_queue_rejects_bad_lengths);
  RUN_TEST(test_tagged_frame_replaces_in_place);
  return UNITY_END();
}
