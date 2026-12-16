/**
 * @file tests/unit/test_velvet_clipboard.cpp
 * @brief Unit tests for Velvet Clipboard Sync v1 constants, mode parsing, UTF-8 safe truncation, and wire framing.
 */

#include "../tests_common.h"

// standard includes
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// lib includes
extern "C" {
#include <moonlight-common-c/src/Input.h>
}

// local includes
#include "src/input.h"
#include "src/platform/common.h"
#include "src/utility.h"
#include "src/velvet_clipboard.h"
#include "src/velvet_multitouch.h"

namespace {
  /** @brief Construct a clipboard paste packet with the normal input header. */
  std::vector<std::uint8_t> make_paste_packet(std::string_view text) {
    const NV_INPUT_HEADER header {
      util::endian::big(static_cast<std::uint32_t>(sizeof(std::uint32_t) + text.size())),
      util::endian::little(velvet_clipboard::paste_input_magic),
    };
    std::vector<std::uint8_t> packet(sizeof(header) + text.size());
    std::memcpy(packet.data(), &header, sizeof(header));
    std::copy(text.begin(), text.end(), packet.begin() + sizeof(header));
    return packet;
  }
}  // namespace

TEST(VelvetClipboardTest, FeatureFlagsAndPacketTypesHaveNoCollisions) {
  EXPECT_EQ(velvet_clipboard::host_feature, 0x00040000u);
  EXPECT_EQ(velvet_clipboard::client_feature, 0x00040000u);
  EXPECT_EQ(velvet_clipboard::packet_type_clipboard_text, 0x5562u);
  EXPECT_EQ(velvet_clipboard::packet_type_set_clipboard_sync_mode, 0x5563u);
  EXPECT_EQ(velvet_clipboard::paste_input_magic, 0x5564u);
  EXPECT_EQ(velvet_clipboard::paste_feature, 0x00080000u);
  EXPECT_EQ(velvet_clipboard::paste_feature & (velvet_clipboard::host_feature | velvet_multitouch::host_feature | 0x00010000u), 0u);
#ifdef _WIN32
  EXPECT_EQ(velvet_clipboard::host_features, velvet_clipboard::host_feature | velvet_clipboard::paste_feature);
#else
  EXPECT_EQ(velvet_clipboard::host_features, 0u);
#endif

  EXPECT_EQ(velvet_clipboard::host_feature & 0x00010000u, 0u);  // local cursor
  EXPECT_EQ(velvet_clipboard::host_feature & velvet_multitouch::host_feature, 0u);

  EXPECT_TRUE(velvet_clipboard::client_supports_clipboard_sync(0x00040000u));
  EXPECT_TRUE(velvet_clipboard::client_supports_clipboard_sync(0x00070000u));
  EXPECT_FALSE(velvet_clipboard::client_supports_clipboard_sync(0u));
  EXPECT_FALSE(velvet_clipboard::client_supports_clipboard_sync(0x00030000u));
}

TEST(VelvetClipboardTest, ParsesModeRequestsSafely) {
  velvet_clipboard::mode_request_t req {};

  EXPECT_FALSE(velvet_clipboard::parse_mode_request("", req));
  EXPECT_FALSE(velvet_clipboard::parse_mode_request(std::string_view {"\x01", 1}, req));

  const std::string enable_payload {'\x01', '\x00'};
  ASSERT_TRUE(velvet_clipboard::parse_mode_request(enable_payload, req));
  EXPECT_TRUE(req.enabled);
  EXPECT_EQ(req.flags, 0u);

  const std::string disable_payload {'\x00', '\x02'};
  ASSERT_TRUE(velvet_clipboard::parse_mode_request(disable_payload, req));
  EXPECT_FALSE(req.enabled);
  EXPECT_EQ(req.flags, 2u);
}

TEST(VelvetClipboardTest, TruncatesUtf8WithoutSplittingMultibyteCodePoints) {
  // "a" (1B) + "\xC3\xA7" ('ç', 2B) + "\xF0\x9F\x98\x80" (emoji, 4B) = 7 bytes total
  const std::string sample = "a\xC3\xA7\xF0\x9F\x98\x80";
  bool truncated = false;

  EXPECT_EQ(velvet_clipboard::truncate_utf8_to_limit(sample, 7u, truncated), sample);
  EXPECT_FALSE(truncated);

  // Cutting inside the 4-byte emoji at limit 5 must rewind cleanly to byte 3 ("a\xC3\xA7")
  EXPECT_EQ(velvet_clipboard::truncate_utf8_to_limit(sample, 5u, truncated), "a\xC3\xA7");
  EXPECT_TRUE(truncated);

  // Cutting inside the 2-byte 'ç' at limit 2 must rewind to byte 1 ("a")
  EXPECT_EQ(velvet_clipboard::truncate_utf8_to_limit(sample, 2u, truncated), "a");
  EXPECT_TRUE(truncated);
}

TEST(VelvetClipboardTest, SerializesWirePayloadInLittleEndianAndBoundsMaxSize) {
  const auto normal = velvet_clipboard::serialize_clipboard_text_payload("Ol\xC3\xA1");
  ASSERT_EQ(normal.size(), velvet_clipboard::header_bytes + 4u);
  EXPECT_EQ(normal[0], velvet_clipboard::protocol_version);
  EXPECT_EQ(normal[1], velvet_clipboard::format_utf8);
  EXPECT_EQ(normal[2], 0u);
  EXPECT_EQ(normal[3], 0u);
  EXPECT_EQ(normal[4], 4u);
  EXPECT_EQ(normal[5], 0u);
  EXPECT_EQ(normal[6], 0u);
  EXPECT_EQ(normal[7], 0u);

  const std::string huge(velvet_clipboard::max_text_bytes + 500u, 'x');
  const auto bounded = velvet_clipboard::serialize_clipboard_text_payload(huge);
  ASSERT_EQ(bounded.size(), velvet_clipboard::max_payload_bytes);
  EXPECT_EQ(bounded[2], velvet_clipboard::flag_truncated);
  const std::uint32_t decoded_len =
    static_cast<std::uint32_t>(bounded[4]) |
    (static_cast<std::uint32_t>(bounded[5]) << 8) |
    (static_cast<std::uint32_t>(bounded[6]) << 16) |
    (static_cast<std::uint32_t>(bounded[7]) << 24);
  EXPECT_EQ(decoded_len, velvet_clipboard::max_text_bytes);
}

TEST(VelvetClipboardTest, ValidatesClipboardPasteInputFraming) {
  const auto unicode = make_paste_packet("Ol\xC3\xA1\n");
  EXPECT_TRUE(input::testing::is_valid_input_packet(unicode));
  EXPECT_TRUE(input::testing::is_valid_input_packet(make_paste_packet(std::string(velvet_clipboard::max_text_bytes, 'x'))));

  EXPECT_FALSE(input::testing::is_valid_input_packet(make_paste_packet("")));
  EXPECT_FALSE(input::testing::is_valid_input_packet(make_paste_packet(std::string_view {"a\0b", 3u})));
  EXPECT_FALSE(input::testing::is_valid_input_packet(make_paste_packet(std::string(velvet_clipboard::max_text_bytes + 1u, 'x'))));

  auto truncated = unicode;
  truncated.pop_back();
  EXPECT_FALSE(input::testing::is_valid_input_packet(truncated));

  auto trailing_bytes = unicode;
  trailing_bytes.push_back('x');
  EXPECT_FALSE(input::testing::is_valid_input_packet(trailing_bytes));
}

#ifdef _WIN32
TEST(VelvetClipboardTest, RejectsClipboardPasteFromSessionsWithoutNegotiatedSupport) {
  auto platform_input = platf::input();
  ASSERT_TRUE(platform_input);
  input::testing::set_platform_input(std::move(platform_input));
  input::testing::set_input_task_sink([](std::shared_ptr<input::input_t>) {
  });
  auto cleanup = util::fail_guard([]() {
    input::testing::set_input_task_sink({});
    input::terminate_gamepads("clipboard-paste");
    input::testing::set_platform_input({});
  });

  auto stream_input = input::alloc(std::make_shared<safe::mail_raw_t>(), "clipboard-paste");
  input::passthrough(stream_input, make_paste_packet("local text"));
  EXPECT_EQ(input::testing::queued_input_packet_count(stream_input), 0u);

  input::passthrough(stream_input, make_paste_packet("local text"), true);
  EXPECT_EQ(input::testing::queued_input_packet_count(stream_input), 1u);
}
#endif
