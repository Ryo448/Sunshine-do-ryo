/**
 * @file src/cursor_shape.h
 * @brief Declarations for Velvet Local Cursor Protocol shape capture and wire serialization.
 */
#pragma once

// standard includes
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace cursor_shape {
  constexpr std::uint32_t VELVET_LOCAL_CURSOR_FLAG = 0x00010000u;  ///< Server SDP capability bit for Velvet local cursor support.
  constexpr std::uint32_t ML_FF_VELVET_LOCAL_CURSOR = 0x00010000u;  ///< Client SDP capability bit for Velvet local cursor support.

  constexpr std::uint8_t CURSOR_FLAG_VISIBLE = 0x01u;  ///< Cursor shape flag bit indicating cursor visibility.
  constexpr std::uint8_t CURSOR_FLAG_HAS_IMAGE = 0x02u;  ///< Cursor shape flag bit indicating RGBA8888 pixel data is included.

  constexpr std::uint8_t CURSOR_FORMAT_RGBA8888 = 0u;  ///< Pixel format identifier for straight RGBA8888 cursor bitmaps.
  constexpr std::uint16_t MAX_CURSOR_DIMENSION = 96u;  ///< Maximum cursor width or height transmitted over the control stream.
  constexpr std::size_t CURSOR_SHAPE_HEADER_SIZE = 14u;  ///< Packed byte size of the 0x5560 payload header.
  constexpr std::size_t MAX_CURSOR_SHAPE_PAYLOAD_SIZE =
    CURSOR_SHAPE_HEADER_SIZE + static_cast<std::size_t>(MAX_CURSOR_DIMENSION) * MAX_CURSOR_DIMENSION * 4u;  ///< Maximum byte size of a 0x5560 cursor shape payload.

#pragma pack(push, 1)

  /**
   * @brief Packed Little-Endian payload header for Velvet control packet 0x5560.
   */
  struct cursor_shape_payload_header_t {
    std::uint8_t flags;  ///< Bit 0: visible, bit 1: has_image.
    std::uint8_t format;  ///< Pixel format identifier (0 = RGBA8888).
    std::uint16_t width;  ///< Bitmap width in pixels (0 when !has_image, max 96).
    std::uint16_t height;  ///< Bitmap height in pixels (0 when !has_image, max 96).
    std::int16_t hotspot_x;  ///< Hotspot X coordinate in pixels from the top-left corner.
    std::int16_t hotspot_y;  ///< Hotspot Y coordinate in pixels from the top-left corner.
    std::uint32_t shape_hash;  ///< 32-bit FNV-1a hash of (width, height, hotspotX, hotspotY, RGBA bytes).
  };

#pragma pack(pop)

  static_assert(sizeof(cursor_shape_payload_header_t) == CURSOR_SHAPE_HEADER_SIZE, "Cursor shape payload header must be 14 bytes");

  /**
   * @brief Normalized host cursor shape and visibility snapshot in straight RGBA8888 format.
   */
  struct cursor_shape_t {
    bool visible = false;  ///< Whether the host cursor is currently visible.
    std::uint16_t width = 0;  ///< Normalized bitmap width in pixels (at most 96).
    std::uint16_t height = 0;  ///< Normalized bitmap height in pixels (at most 96).
    std::int16_t hotspot_x = 0;  ///< Normalized hotspot X coordinate in pixels.
    std::int16_t hotspot_y = 0;  ///< Normalized hotspot Y coordinate in pixels.
    std::uint32_t shape_hash = 0;  ///< 32-bit FNV-1a hash of the normalized shape metadata and pixels.
    std::vector<std::uint8_t> rgba;  ///< Straight RGBA8888 pixel buffer of size width * height * 4.
  };

  /**
   * @brief Per-session cursor deduplication and fast-path capture state.
   */
  struct cursor_shape_tracker_t {
    bool has_sent = false;  ///< Whether at least one 0x5560 packet has been sent in the current local cursor mode activation.
    bool last_visible = false;  ///< Visibility value sent in the previous 0x5560 packet.
    bool has_cached_bitmap = false;  ///< Whether the client currently holds a cached bitmap from an earlier full update.
    std::uint32_t last_shape_hash = 0;  ///< Shape hash of the last bitmap transmitted with has_image set.

    std::uintptr_t last_cursor_handle = 0;  ///< Native cursor handle sampled during the previous poll.
    std::chrono::steady_clock::time_point last_extract_time {};  ///< Timestamp of the previous full bitmap extraction.
    std::chrono::steady_clock::time_point last_desktop_sync_time {};  ///< Timestamp of the previous desktop-sync retry.
    std::optional<cursor_shape_t> cached_shape;  ///< Most recently extracted host cursor shape for handle fast-path reuse.

    /**
     * @brief Reset all deduplication and capture cache state.
     */
    void reset();

    /**
     * @brief Build a serialized 0x5560 payload if visibility or cursor shape changed since the last update.
     *
     * @param shape Latest captured host cursor shape.
     * @param force_full When true, bypass deduplication and send the full bitmap if visible.
     * @return Serialized 0x5560 payload bytes when a packet should be sent, or `std::nullopt` if unchanged.
     */
    std::optional<std::vector<std::uint8_t>> build_update_payload(const cursor_shape_t &shape, bool force_full = false);
  };

  /**
   * @brief Compute the 32-bit FNV-1a hash over normalized cursor geometry and RGBA8888 pixels.
   *
   * @param width Bitmap width in pixels.
   * @param height Bitmap height in pixels.
   * @param hotspot_x Hotspot X coordinate in pixels.
   * @param hotspot_y Hotspot Y coordinate in pixels.
   * @param rgba Straight RGBA8888 pixel bytes.
   * @return Deterministic 32-bit FNV-1a hash.
   */
  std::uint32_t compute_cursor_shape_hash(
    std::uint16_t width,
    std::uint16_t height,
    std::int16_t hotspot_x,
    std::int16_t hotspot_y,
    std::span<const std::uint8_t> rgba
  );

  /**
   * @brief Convert a Windows color cursor DIB and optional expanded 32-bit AND mask to straight RGBA8888.
   *
   * Handles both 32-bit alpha-channel cursors and legacy alpha-zero or masked-color cursors,
   * rendering inverted XOR pixels visibly with a contrasting outline.
   *
   * @param width Cursor width in pixels.
   * @param height Cursor height in pixels.
   * @param color_bgra Top-down 32-bit BGRA color bitmap bytes (`width * height * 4`).
   * @param mask_bgra Optional top-down 32-bit expanded AND mask bytes (`width * height * 4`, 0 = opaque, non-zero = transparent/XOR).
   * @return Straight RGBA8888 pixel buffer of size `width * height * 4`.
   */
  std::vector<std::uint8_t> convert_color_bgra_to_rgba(
    std::uint32_t width,
    std::uint32_t height,
    std::span<const std::uint8_t> color_bgra,
    std::span<const std::uint8_t> mask_bgra
  );

  /**
   * @brief Convert a Windows monochrome cursor's expanded AND and XOR masks to straight RGBA8888.
   *
   * Renders XOR-inverted pixels (such as the standard Windows I-beam text cursor) as opaque dark pixels
   * with a crisp white halo outline so the cursor remains visible on both light and dark backgrounds.
   *
   * @param width Cursor width in pixels.
   * @param height Cursor height in pixels (half of the double-height monochrome mask bitmap).
   * @param and_mask_bgra Top-down 32-bit expanded AND mask bytes (`width * height * 4`).
   * @param xor_mask_bgra Top-down 32-bit expanded XOR mask bytes (`width * height * 4`).
   * @return Straight RGBA8888 pixel buffer of size `width * height * 4`.
   */
  std::vector<std::uint8_t> convert_monochrome_mask_to_rgba(
    std::uint32_t width,
    std::uint32_t height,
    std::span<const std::uint8_t> and_mask_bgra,
    std::span<const std::uint8_t> xor_mask_bgra
  );

  /**
   * @brief Proportionally downscale an RGBA8888 cursor if either dimension exceeds 96 pixels and compute its hash.
   *
   * @param src_w Source bitmap width in pixels.
   * @param src_h Source bitmap height in pixels.
   * @param hotspot_x Source hotspot X coordinate in pixels.
   * @param hotspot_y Source hotspot Y coordinate in pixels.
   * @param rgba Source straight RGBA8888 pixel buffer.
   * @return Normalized visible cursor shape ready for serialization.
   */
  cursor_shape_t normalize_and_downscale_cursor(
    std::uint32_t src_w,
    std::uint32_t src_h,
    std::int32_t hotspot_x,
    std::int32_t hotspot_y,
    std::vector<std::uint8_t> rgba
  );

  /**
   * @brief Serialize a cursor shape snapshot into the packed Little-Endian 0x5560 wire payload.
   *
   * @param shape Normalized cursor shape and visibility state.
   * @param include_image When true and the cursor is visible with pixels, include pixel data and set `CURSOR_FLAG_HAS_IMAGE`.
   * @return Packed payload bytes ready to place after `control_header_v2`.
   */
  std::vector<std::uint8_t> serialize_cursor_shape_payload(const cursor_shape_t &shape, bool include_image);

  /**
   * @brief Capture the current host OS cursor visibility and normalized RGBA8888 shape.
   *
   * @param tracker Per-session tracker used to cache native handle extractions and rate-limit desktop sync retries.
   * @param force_refresh When true, bypass handle caching and re-extract the bitmap from the OS.
   * @return Captured cursor shape snapshot, or `std::nullopt` if cursor capture is unavailable on this platform or call.
   */
  std::optional<cursor_shape_t> capture_cursor_shape(cursor_shape_tracker_t &tracker, bool force_refresh = false);
}  // namespace cursor_shape
