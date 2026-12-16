/**
 * @file tests/unit/test_remote_microphone.cpp
 * @brief Regression tests for Duo-compatible remote microphone packets.
 */
// test includes
#include "../tests_common.h"

// standard includes
#include <array>

// local includes
#include "src/remote_microphone.h"

TEST(RemoteMicrophoneTest, ReadsDuoWireFormat) {
  constexpr std::array<unsigned char, 10> packet {0x12, 0x34, 0x00, 0x02, 0xDE, 0xAD, 0xBE, 0xEF, 0x78, 0x79};
  remote_microphone::frame_t frame {};
  ASSERT_TRUE(remote_microphone::parse(packet, frame));
  EXPECT_EQ(frame.sequence, 0x1234);
  EXPECT_EQ(frame.timestamp, 0xDEADBEEFU);
  ASSERT_EQ(frame.opus.size(), 2U);
  EXPECT_EQ(frame.opus[0], 0x78);
  EXPECT_EQ(frame.opus[1], 0x79);
  EXPECT_EQ(remote_microphone::packet_type, 0x5510);
  EXPECT_EQ(remote_microphone::host_feature, 0x100U);
  EXPECT_EQ(remote_microphone::client_feature, 0x04U);
  EXPECT_EQ(remote_microphone::frame_samples, 960);
}

TEST(RemoteMicrophoneTest, RejectsMissingOversizedAndInconsistentPayloads) {
  std::array<unsigned char, remote_microphone::header_bytes + remote_microphone::max_opus_bytes + 1> buffer {};
  remote_microphone::frame_t frame {};
  const std::span bytes {buffer};
  EXPECT_FALSE(remote_microphone::parse(bytes.first(8), frame));
  EXPECT_FALSE(remote_microphone::parse(bytes, frame));
  EXPECT_FALSE(remote_microphone::parse(bytes.first(9), frame));
  buffer[3] = 2;
  EXPECT_FALSE(remote_microphone::parse(bytes.first(9), frame));
  EXPECT_TRUE(remote_microphone::parse(bytes.first(10), frame));
}

TEST(RemoteMicrophoneTest, RejectsDuplicateAndLateFramesAcrossWrap) {
  EXPECT_TRUE(remote_microphone::newer(0, 0xFFFF));
  EXPECT_FALSE(remote_microphone::newer(0, 0));
  EXPECT_FALSE(remote_microphone::newer(0xFFFF, 0));
}

TEST(RemoteMicrophoneTest, RequiresNegotiationAndDecryptedControl) {
  EXPECT_TRUE(remote_microphone::allowed(0x07, 13, true));
  EXPECT_FALSE(remote_microphone::allowed(0x03, 13, true));
  EXPECT_FALSE(remote_microphone::allowed(0x04, 1, true));
  EXPECT_FALSE(remote_microphone::allowed(0x04, 13, false));
  EXPECT_FALSE(remote_microphone::available({}));
}
