/**
 * @file tests/unit/test_velvet_cursor.cpp
 * @brief Unit tests for the Velvet Local Cursor Protocol constants, wire serialization,
 *        Windows cursor conversions, proportional downscaling, FNV-1a hashing, and deduplication.
 */

// test includes
#include "../tests_common.h"

// standard includes
#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

// local includes
#include <src/duomic_protocol.h>
#include <src/platform/common.h>
#include <src/velvet_cursor_protocol.h>

TEST(VelvetCursorProtocol, FeatureFlagsAndPacketTypesHaveNoCollisions) {
  EXPECT_EQ(velvet_cursor::host_feature, 0x00010000u);
  EXPECT_EQ(velvet_cursor::client_feature, 0x00010000u);
  EXPECT_EQ(velvet_cursor::packet_type_cursor_shape, 0x5560u);
  EXPECT_EQ(velvet_cursor::packet_type_set_local_cursor_mode, 0x5561u);

  // Must not collide with Duo microphone flags or platform capabilities
  EXPECT_EQ(velvet_cursor::host_feature & duomic::host_feature, 0u);
  EXPECT_EQ(velvet_cursor::client_feature & duomic::client_feature, 0u);
  EXPECT_EQ(velvet_cursor::host_feature & platf::platform_caps::pen_touch, 0u);
  EXPECT_EQ(velvet_cursor::host_feature & platf::platform_caps::controller_touch, 0u);

  EXPECT_TRUE(velvet_cursor::client_supports_local_cursor(0x00010000u));
  EXPECT_TRUE(velvet_cursor::client_supports_local_cursor(0x00010005u));
  EXPECT_FALSE(velvet_cursor::client_supports_local_cursor(0u));
  EXPECT_FALSE(velvet_cursor::client_supports_local_cursor(duomic::client_feature));
}

TEST(VelvetCursorProtocol, ModeRequestParsing) {
  velvet_cursor::mode_request_t req {};

  EXPECT_FALSE(velvet_cursor::parse_mode_request("", req));
  EXPECT_FALSE(velvet_cursor::parse_mode_request(std::string_view {"\x01", 1}, req));

  const std::string enable_payload {'\x01', '\x00'};
  ASSERT_TRUE(velvet_cursor::parse_mode_request(enable_payload, req));
  EXPECT_TRUE(req.enabled);
  EXPECT_EQ(req.flags, 0u);

  const std::string disable_payload {'\x00', '\x00'};
  ASSERT_TRUE(velvet_cursor::parse_mode_request(disable_payload, req));
  EXPECT_FALSE(req.enabled);
  EXPECT_EQ(req.flags, 0u);
}

TEST(VelvetCursorProtocol, WireSerializationLittleEndianLayout) {
  const std::vector<std::uint8_t> pixels = {
    0x11, 0x22, 0x33, 0xFF,
    0x44, 0x55, 0x66, 0x80,
  };
  const auto hash = velvet_cursor::compute_shape_hash(2, 1, -3, 7, pixels);
  const auto payload = velvet_cursor::serialize_cursor_shape_payload(true, true, 2, 1, -3, 7, hash, pixels);

  ASSERT_EQ(payload.size(), velvet_cursor::shape_header_bytes + pixels.size());
  EXPECT_EQ(payload[0], velvet_cursor::flag_visible | velvet_cursor::flag_has_image);
  EXPECT_EQ(payload[1], velvet_cursor::format_rgba8888);
  // width = 2 (LE)
  EXPECT_EQ(payload[2], 0x02u);
  EXPECT_EQ(payload[3], 0x00u);
  // height = 1 (LE)
  EXPECT_EQ(payload[4], 0x01u);
  EXPECT_EQ(payload[5], 0x00u);
  // hotspotX = -3 (0xFFFD LE)
  EXPECT_EQ(payload[6], 0xFDu);
  EXPECT_EQ(payload[7], 0xFFu);
  // hotspotY = 7 (LE)
  EXPECT_EQ(payload[8], 0x07u);
  EXPECT_EQ(payload[9], 0x00u);
  // shapeHash (LE)
  const std::uint32_t decoded_hash =
    static_cast<std::uint32_t>(payload[10]) |
    (static_cast<std::uint32_t>(payload[11]) << 8) |
    (static_cast<std::uint32_t>(payload[12]) << 16) |
    (static_cast<std::uint32_t>(payload[13]) << 24);
  EXPECT_EQ(decoded_hash, hash);

  for (std::size_t i = 0; i < pixels.size(); ++i) {
    EXPECT_EQ(payload[velvet_cursor::shape_header_bytes + i], pixels[i]);
  }
}

TEST(VelvetCursorProtocol, ConvertsColorBgraWithAlphaToStraightRgba) {
  // Windows 32bpp BGRA in Little-Endian uint32_t: 0xAARRGGBB
  const std::array<std::uint32_t, 2> color_bgra = {
    0xFF102030u,  // R=0x10, G=0x20, B=0x30, A=0xFF
    0x80AABBCCu,  // R=0xAA, G=0xBB, B=0xCC, A=0x80
  };
  const auto rgba = velvet_cursor::convert_color_bgra_to_rgba(2, 1, color_bgra, {});
  ASSERT_EQ(rgba.size(), 8u);
  EXPECT_EQ(rgba[0], 0x10u);
  EXPECT_EQ(rgba[1], 0x20u);
  EXPECT_EQ(rgba[2], 0x30u);
  EXPECT_EQ(rgba[3], 0xFFu);
  EXPECT_EQ(rgba[4], 0xAAu);
  EXPECT_EQ(rgba[5], 0xBBu);
  EXPECT_EQ(rgba[6], 0xCCu);
  EXPECT_EQ(rgba[7], 0x80u);
}

TEST(VelvetCursorProtocol, ConvertsZeroAlphaColorCursorUsingAndMask) {
  const std::array<std::uint32_t, 3> color_bgra = {
    0x00112233u,  // opaque color (AND=0)
    0x00000000u,  // transparent (AND=1, RGB=0)
    0x00FFFFFFu,  // XOR invert white (AND=1, RGB=FFFFFF)
  };
  const std::array<std::uint32_t, 3> and_mask = {
    0x00000000u,  // AND=0
    0x00FFFFFFu,  // AND=1
    0x00FFFFFFu,  // AND=1
  };
  const auto rgba = velvet_cursor::convert_color_bgra_to_rgba(3, 1, color_bgra, and_mask);
  ASSERT_EQ(rgba.size(), 12u);

  // Pixel 0: opaque color (R=0x11, G=0x22, B=0x33, A=255)
  EXPECT_EQ(rgba[0], 0x11u);
  EXPECT_EQ(rgba[1], 0x22u);
  EXPECT_EQ(rgba[2], 0x33u);
  EXPECT_EQ(rgba[3], 0xFFu);

  // Pixel 1: was transparent, adjacent to XOR invert pixel 2 -> 1px opaque white outline
  EXPECT_EQ(rgba[4], 0xFFu);
  EXPECT_EQ(rgba[5], 0xFFu);
  EXPECT_EQ(rgba[6], 0xFFu);
  EXPECT_EQ(rgba[7], 0xFFu);

  // Pixel 2: XOR invert core rendered as opaque black
  EXPECT_EQ(rgba[8], 0x00u);
  EXPECT_EQ(rgba[9], 0x00u);
  EXPECT_EQ(rgba[10], 0x00u);
  EXPECT_EQ(rgba[11], 0xFFu);
}

TEST(VelvetCursorProtocol, ConvertsMonochromeIBeamToVisibleRgbaWithOutline) {
  // 3x3 monochrome cursor with single center pixel inverted (AND=1, XOR=1), rest transparent (AND=1, XOR=0)
  std::array<std::uint32_t, 9> and_mask;
  and_mask.fill(0x00FFFFFFu);
  std::array<std::uint32_t, 9> xor_mask {};
  xor_mask[4] = 0x00FFFFFFu;  // center (1, 1)

  const auto rgba = velvet_cursor::convert_monochrome_masks_to_rgba(3, 3, and_mask, xor_mask);
  ASSERT_EQ(rgba.size(), 36u);

  auto pixel_alpha = [&](int x, int y) {
    return rgba[(static_cast<std::size_t>(y) * 3u + static_cast<std::size_t>(x)) * 4u + 3u];
  };
  auto pixel_r = [&](int x, int y) {
    return rgba[(static_cast<std::size_t>(y) * 3u + static_cast<std::size_t>(x)) * 4u + 0u];
  };

  // Center is opaque black
  EXPECT_EQ(pixel_alpha(1, 1), 255u);
  EXPECT_EQ(pixel_r(1, 1), 0u);

  // 4-neighbors get opaque white outline
  EXPECT_EQ(pixel_alpha(1, 0), 255u);
  EXPECT_EQ(pixel_r(1, 0), 255u);
  EXPECT_EQ(pixel_alpha(1, 2), 255u);
  EXPECT_EQ(pixel_r(1, 2), 255u);
  EXPECT_EQ(pixel_alpha(0, 1), 255u);
  EXPECT_EQ(pixel_r(0, 1), 255u);
  EXPECT_EQ(pixel_alpha(2, 1), 255u);
  EXPECT_EQ(pixel_r(2, 1), 255u);

  // Corners remain transparent
  EXPECT_EQ(pixel_alpha(0, 0), 0u);
  EXPECT_EQ(pixel_alpha(2, 2), 0u);
}

TEST(VelvetCursorProtocol, DownscalesOversizedCursorsAndHotspotProportionally) {
  std::uint16_t width = 192;
  std::uint16_t height = 96;
  std::int16_t hx = 64;
  std::int16_t hy = 32;
  std::vector<std::uint8_t> rgba(std::size_t {width} * std::size_t {height} * 4u, 0xFFu);

  velvet_cursor::downscale_if_needed(width, height, hx, hy, rgba);

  EXPECT_EQ(width, 96u);
  EXPECT_EQ(height, 48u);
  EXPECT_EQ(hx, 32);
  EXPECT_EQ(hy, 16);
  EXPECT_EQ(rgba.size(), std::size_t {96} * std::size_t {48} * 4u);

  const auto payload = velvet_cursor::serialize_cursor_shape_payload(
    true,
    true,
    width,
    height,
    hx,
    hy,
    velvet_cursor::compute_shape_hash(width, height, hx, hy, rgba),
    rgba
  );
  EXPECT_LE(payload.size(), velvet_cursor::max_shape_payload_bytes);
}

TEST(VelvetCursorProtocol, SessionDeduplicationAndVisibilityCaching) {
  velvet_cursor::session_dedup_state_t dedup {};

  velvet_cursor::cursor_image_t arrow {};
  arrow.visible = true;
  arrow.width = 2;
  arrow.height = 2;
  arrow.hotspot_x = 1;
  arrow.hotspot_y = 0;
  arrow.rgba.assign(16, 0xFFu);
  arrow.shape_hash = velvet_cursor::compute_shape_hash(arrow.width, arrow.height, arrow.hotspot_x, arrow.hotspot_y, arrow.rgba);

  // 1. Initial send includes full bitmap
  auto p1 = dedup.build_update_payload(arrow);
  ASSERT_TRUE(p1.has_value());
  EXPECT_EQ((*p1)[0], velvet_cursor::flag_visible | velvet_cursor::flag_has_image);
  EXPECT_EQ(p1->size(), velvet_cursor::shape_header_bytes + 16u);

  // 2. Identical snapshot is deduplicated
  EXPECT_FALSE(dedup.build_update_payload(arrow).has_value());

  // 3. Hide cursor -> 14-byte invisible packet
  velvet_cursor::cursor_image_t hidden {};
  hidden.visible = false;
  auto p2 = dedup.build_update_payload(hidden);
  ASSERT_TRUE(p2.has_value());
  EXPECT_EQ((*p2)[0], 0u);
  EXPECT_EQ(p2->size(), velvet_cursor::shape_header_bytes);

  // 4. Duplicate hidden snapshot is deduplicated
  EXPECT_FALSE(dedup.build_update_payload(hidden).has_value());

  // 5. Same cursor reappears -> 14-byte visibility-only update reusing cached bitmap
  auto p3 = dedup.build_update_payload(arrow);
  ASSERT_TRUE(p3.has_value());
  EXPECT_EQ((*p3)[0], velvet_cursor::flag_visible);
  EXPECT_EQ(p3->size(), velvet_cursor::shape_header_bytes);

  // 6. Reset (e.g. re-enable via 0x5561) forces full bitmap transmission again
  dedup.reset();
  auto p4 = dedup.build_update_payload(arrow);
  ASSERT_TRUE(p4.has_value());
  EXPECT_EQ((*p4)[0], velvet_cursor::flag_visible | velvet_cursor::flag_has_image);
  EXPECT_EQ(p4->size(), velvet_cursor::shape_header_bytes + 16u);
}

TEST(VelvetCursorProtocol, SystemCursorMappingsAndVisibleAlphaDetection) {
  EXPECT_EQ(velvet_cursor::kSystemCursorMappings.size(), 16u);
  EXPECT_EQ(velvet_cursor::kSystemCursorMappings[0].ocr_id, 32512u);
  EXPECT_EQ(velvet_cursor::kSystemCursorMappings[0].reg_value, L"Arrow");
  EXPECT_EQ(velvet_cursor::kSystemCursorMappings[11].ocr_id, 32649u);
  EXPECT_EQ(velvet_cursor::kSystemCursorMappings[11].reg_value, L"Hand");
  EXPECT_EQ(velvet_cursor::kSystemCursorMappings[15].ocr_id, 32672u);
  EXPECT_EQ(velvet_cursor::kSystemCursorMappings[15].reg_value, L"Person");

  velvet_cursor::cursor_image_t transparent {};
  transparent.visible = true;
  transparent.width = 2;
  transparent.height = 2;
  transparent.rgba.assign(16, 0x00u);
  EXPECT_FALSE(velvet_cursor::has_any_visible_alpha(transparent));

  velvet_cursor::cursor_image_t visible_cursor = transparent;
  visible_cursor.rgba[7] = 0x01u;
  EXPECT_TRUE(velvet_cursor::has_any_visible_alpha(visible_cursor));
}
