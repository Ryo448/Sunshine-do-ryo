/**
 * @file tests/unit/test_cursor_shape.cpp
 * @brief Unit tests for Velvet Local Cursor Protocol shape conversion, scaling, hashing, and serialization.
 */

// test includes
#include "../tests_common.h"

// standard includes
#include <cstdint>
#include <cstring>
#include <vector>

// local includes
#include <src/cursor_shape.h>
#include <src/globals.h>
#include <src/utility.h>

/**
 * @brief Verify 32-bit FNV-1a cursor shape hashing is deterministic and sensitive to metadata and pixels.
 */
TEST(CursorShapeTest, ComputesDeterministicFnv1aHash) {
  const std::vector<std::uint8_t> rgba {255, 0, 0, 255, 0, 255, 0, 255};
  const auto hash1 = cursor_shape::compute_cursor_shape_hash(2, 1, 0, 0, rgba);
  const auto hash2 = cursor_shape::compute_cursor_shape_hash(2, 1, 0, 0, rgba);
  const auto hash_hotspot = cursor_shape::compute_cursor_shape_hash(2, 1, 1, 0, rgba);
  const std::vector<std::uint8_t> rgba_diff {255, 0, 0, 255, 0, 0, 255, 255};
  const auto hash_pixels = cursor_shape::compute_cursor_shape_hash(2, 1, 0, 0, rgba_diff);

  EXPECT_EQ(hash1, hash2);
  EXPECT_NE(hash1, hash_hotspot);
  EXPECT_NE(hash1, hash_pixels);
}

/**
 * @brief Verify 32-bit BGRA color cursors with alpha convert directly to straight RGBA8888.
 */
TEST(CursorShapeTest, ConvertsAlphaBgraColorCursorToRgba) {
  const std::vector<std::uint8_t> bgra {
    10, 20, 30, 255,  // pixel 0: B=10, G=20, R=30, A=255
    40, 50, 60, 128,  // pixel 1: B=40, G=50, R=60, A=128
  };

  const auto rgba = cursor_shape::convert_color_bgra_to_rgba(2, 1, bgra, {});
  const std::vector<std::uint8_t> expected {
    30, 20, 10, 255,
    60, 50, 40, 128,
  };
  EXPECT_EQ(rgba, expected);
}

/**
 * @brief Verify alpha-zero color cursors use the AND mask to set opaque, transparent, and visible XOR pixels.
 */
TEST(CursorShapeTest, ConvertsAlphaZeroMaskedColorCursorToRgba) {
  const std::vector<std::uint8_t> bgra {
    10, 20, 30, 0,     // opaque color (mask = 0)
    0, 0, 0, 0,        // transparent (mask = 1, color = 0)
    255, 255, 255, 0,  // white XOR invert (mask = 1, color = white)
  };
  const std::vector<std::uint8_t> mask {
    0, 0, 0, 0,
    255, 255, 255, 0,
    255, 255, 255, 0,
  };

  const auto rgba = cursor_shape::convert_color_bgra_to_rgba(3, 1, bgra, mask);
  ASSERT_EQ(rgba.size(), 12u);

  // Pixel 0: opaque color with alpha=255
  EXPECT_EQ(rgba[0], 30u);
  EXPECT_EQ(rgba[1], 20u);
  EXPECT_EQ(rgba[2], 10u);
  EXPECT_EQ(rgba[3], 255u);

  // Pixel 1: adjacent to inverted pixel -> white halo outline for visibility
  EXPECT_EQ(rgba[4], 255u);
  EXPECT_EQ(rgba[5], 255u);
  EXPECT_EQ(rgba[6], 255u);
  EXPECT_EQ(rgba[7], 255u);

  // Pixel 2: inverted XOR pixel -> opaque black
  EXPECT_EQ(rgba[8], 0u);
  EXPECT_EQ(rgba[9], 0u);
  EXPECT_EQ(rgba[10], 0u);
  EXPECT_EQ(rgba[11], 255u);
}

/**
 * @brief Verify monochrome I-beam XOR pixels render visibly with opaque dark foreground and white outline halo.
 */
TEST(CursorShapeTest, ConvertsMonochromeCursorWithVisibleXorOutline) {
  // 3x3 cursor with a single XOR-inverted center pixel (1,1), surrounded by transparent pixels.
  std::vector<std::uint8_t> and_mask(9u * 4u, 255u);
  std::vector<std::uint8_t> xor_mask(9u * 4u, 0u);

  // Center pixel (1,1): AND=1, XOR=1 (inverted)
  xor_mask[(1u * 3u + 1u) * 4u + 0u] = 255u;
  xor_mask[(1u * 3u + 1u) * 4u + 1u] = 255u;
  xor_mask[(1u * 3u + 1u) * 4u + 2u] = 255u;

  // Top-left pixel (0,0): AND=0, XOR=0 (opaque black)
  and_mask[0] = 0u;
  and_mask[1] = 0u;
  and_mask[2] = 0u;

  const auto rgba = cursor_shape::convert_monochrome_mask_to_rgba(3, 3, and_mask, xor_mask);
  ASSERT_EQ(rgba.size(), 36u);

  // Center (1,1) is opaque black
  const std::size_t center = (1u * 3u + 1u) * 4u;
  EXPECT_EQ(rgba[center + 0u], 0u);
  EXPECT_EQ(rgba[center + 1u], 0u);
  EXPECT_EQ(rgba[center + 2u], 0u);
  EXPECT_EQ(rgba[center + 3u], 255u);

  // 4-neighbor (1,0) gets opaque white outline halo
  const std::size_t north = (0u * 3u + 1u) * 4u;
  EXPECT_EQ(rgba[north + 0u], 255u);
  EXPECT_EQ(rgba[north + 1u], 255u);
  EXPECT_EQ(rgba[north + 2u], 255u);
  EXPECT_EQ(rgba[north + 3u], 255u);

  // Corner (2,2) stays transparent
  const std::size_t corner = (2u * 3u + 2u) * 4u;
  EXPECT_EQ(rgba[corner + 3u], 0u);

  // Top-left (0,0) stays opaque black
  EXPECT_EQ(rgba[0], 0u);
  EXPECT_EQ(rgba[3], 255u);
}

/**
 * @brief Verify oversized cursors downscale proportionally to at most 96px with scaled hotspots.
 */
TEST(CursorShapeTest, DownscalesOversizedCursorAndScalesHotspot) {
  constexpr std::uint32_t src_w = 192u;
  constexpr std::uint32_t src_h = 96u;
  std::vector<std::uint8_t> rgba(static_cast<std::size_t>(src_w) * src_h * 4u, 255u);

  const auto normalized = cursor_shape::normalize_and_downscale_cursor(src_w, src_h, 64, 32, std::move(rgba));
  EXPECT_TRUE(normalized.visible);
  EXPECT_EQ(normalized.width, 96u);
  EXPECT_EQ(normalized.height, 48u);
  EXPECT_EQ(normalized.hotspot_x, 32);
  EXPECT_EQ(normalized.hotspot_y, 16);
  EXPECT_EQ(normalized.rgba.size(), 96u * 48u * 4u);

  const auto serialized = cursor_shape::serialize_cursor_shape_payload(normalized, true);
  EXPECT_LE(serialized.size(), cursor_shape::MAX_CURSOR_SHAPE_PAYLOAD_SIZE);
  EXPECT_EQ(serialized.size(), cursor_shape::CURSOR_SHAPE_HEADER_SIZE + normalized.rgba.size());
}

/**
 * @brief Verify 0x5560 wire layout and per-session deduplication across hide/show/shape changes.
 */
TEST(CursorShapeTest, SerializesWireFormatAndDeduplicatesUpdates) {
  std::vector<std::uint8_t> pixels {255, 128, 64, 255, 10, 20, 30, 255};
  const auto shape_a = cursor_shape::normalize_and_downscale_cursor(2, 1, 1, 0, pixels);

  cursor_shape::cursor_shape_tracker_t tracker {};

  // First update sends full bitmap
  const auto first = tracker.build_update_payload(shape_a, false);
  ASSERT_TRUE(first.has_value());
  ASSERT_EQ(first->size(), cursor_shape::CURSOR_SHAPE_HEADER_SIZE + 8u);

  cursor_shape::cursor_shape_payload_header_t header {};
  std::memcpy(&header, first->data(), sizeof(header));
  EXPECT_EQ(header.flags, cursor_shape::CURSOR_FLAG_VISIBLE | cursor_shape::CURSOR_FLAG_HAS_IMAGE);
  EXPECT_EQ(header.format, cursor_shape::CURSOR_FORMAT_RGBA8888);
  EXPECT_EQ(util::endian::little(header.width), 2u);
  EXPECT_EQ(util::endian::little(header.height), 1u);
  EXPECT_EQ(util::endian::little(header.hotspot_x), 1);
  EXPECT_EQ(util::endian::little(header.hotspot_y), 0);
  EXPECT_EQ(util::endian::little(header.shape_hash), shape_a.shape_hash);

  // Identical shape is deduplicated
  EXPECT_FALSE(tracker.build_update_payload(shape_a, false).has_value());

  // Hide sends visibility-only hidden update without pixels
  cursor_shape::cursor_shape_t hidden {};
  hidden.visible = false;
  const auto hide_pkt = tracker.build_update_payload(hidden, false);
  ASSERT_TRUE(hide_pkt.has_value());
  ASSERT_EQ(hide_pkt->size(), cursor_shape::CURSOR_SHAPE_HEADER_SIZE);
  std::memcpy(&header, hide_pkt->data(), sizeof(header));
  EXPECT_EQ(header.flags, 0u);
  EXPECT_EQ(util::endian::little(header.width), 0u);
  EXPECT_EQ(util::endian::little(header.height), 0u);
  EXPECT_EQ(util::endian::little(header.shape_hash), 0u);

  // Repeated hide is deduplicated
  EXPECT_FALSE(tracker.build_update_payload(hidden, false).has_value());

  // Re-showing the same cached shape sends visibility-only update reusing cached bitmap
  const auto reshow_pkt = tracker.build_update_payload(shape_a, false);
  ASSERT_TRUE(reshow_pkt.has_value());
  ASSERT_EQ(reshow_pkt->size(), cursor_shape::CURSOR_SHAPE_HEADER_SIZE);
  std::memcpy(&header, reshow_pkt->data(), sizeof(header));
  EXPECT_EQ(header.flags, cursor_shape::CURSOR_FLAG_VISIBLE);
  EXPECT_EQ(util::endian::little(header.width), 0u);
  EXPECT_EQ(util::endian::little(header.height), 0u);
  EXPECT_EQ(util::endian::little(header.shape_hash), shape_a.shape_hash);

  // Force-full (on 0x5561 enable) always transmits full bitmap
  const auto forced_pkt = tracker.build_update_payload(shape_a, true);
  ASSERT_TRUE(forced_pkt.has_value());
  EXPECT_EQ(forced_pkt->size(), cursor_shape::CURSOR_SHAPE_HEADER_SIZE + 8u);
}

/**
 * @brief Verify local cursor video suppression overrides capture_cursor cleanly and restores display_cursor on release.
 */
TEST(CursorShapeTest, VideoCursorSuppressionRespectsManualToggle) {
  const bool orig_display = display_cursor.exchange(true);
  sync_capture_cursor();
  auto restore = util::fail_guard([orig_display]() {
    while (local_cursor_suppression_count() > 0) {
      decrement_local_cursor_suppression();
    }
    display_cursor.store(orig_display);
    sync_capture_cursor();
  });

  EXPECT_TRUE(capture_cursor.load());

  increment_local_cursor_suppression();
  EXPECT_EQ(local_cursor_suppression_count(), 1);
  EXPECT_FALSE(capture_cursor.load());
  EXPECT_TRUE(display_cursor.load());

  decrement_local_cursor_suppression();
  EXPECT_EQ(local_cursor_suppression_count(), 0);
  EXPECT_TRUE(capture_cursor.load());

  // Extra decrement does not underflow
  decrement_local_cursor_suppression();
  EXPECT_EQ(local_cursor_suppression_count(), 0);
}
