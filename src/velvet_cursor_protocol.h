/**
 * @file src/velvet_cursor_protocol.h
 * @brief Shared wire-protocol constants, cursor format conversion, downscaling, FNV-1a hashing,
 *        packet serialization, and per-session deduplication for the Velvet Local Cursor Protocol.
 */

#ifndef SRC_VELVET_CURSOR_PROTOCOL_H_
#define SRC_VELVET_CURSOR_PROTOCOL_H_

// standard includes
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace velvet_cursor {

  /**
   * @brief Feature bit advertised by the host in `a=x-ss-general.featureFlags`.
   *
   * Must match `VELVET_LOCAL_CURSOR_FLAG` on the Velvet client and must not collide with
   * `platf::platform_caps` (`0x01`, `0x02`) or `duomic::host_feature` (`0x100`).
   */
  inline constexpr std::uint32_t host_feature = 0x00010000u;

  /**
   * @brief Feature bit advertised by the client in `a=x-ml-general.featureFlags`.
   *
   * Must match `ML_FF_VELVET_LOCAL_CURSOR` on the Velvet client.
   */
  inline constexpr std::uint32_t client_feature = 0x00010000u;

  /**
   * @brief Control-stream packet type for Server -> Client cursor shape updates.
   */
  inline constexpr std::uint16_t packet_type_cursor_shape = 0x5560u;

  /**
   * @brief Control-stream packet type for Client -> Server local cursor mode toggles.
   */
  inline constexpr std::uint16_t packet_type_set_local_cursor_mode = 0x5561u;

  /**
   * @brief Bit 0 of `0x5560` flags: cursor is currently visible.
   */
  inline constexpr std::uint8_t flag_visible = 0x01u;

  /**
   * @brief Bit 1 of `0x5560` flags: RGBA8888 pixel bitmap follows the 14-byte header.
   */
  inline constexpr std::uint8_t flag_has_image = 0x02u;

  /**
   * @brief Format code `0` in `0x5560`: straight RGBA8888 (4 bytes per pixel: R, G, B, A).
   */
  inline constexpr std::uint8_t format_rgba8888 = 0u;

  /**
   * @brief Maximum width and height of a transmitted cursor bitmap in pixels.
   *
   * Keeping both dimensions <= 96 bounds the `0x5560` payload to 14 + 96*96*4 = 36,878 bytes,
   * so the encrypted control-stream envelope length stays safely within `uint16_t`.
   */
  inline constexpr std::uint16_t max_dimension = 96u;

  /**
   * @brief Expected byte size of the `0x5561` payload (`uint8_t enabled`, `uint8_t flags`).
   */
  inline constexpr std::size_t mode_payload_bytes = 2u;

  /**
   * @brief Fixed packed Little-Endian header size of the `0x5560` payload before pixel bytes.
   */
  inline constexpr std::size_t shape_header_bytes = 14u;

  /**
   * @brief Maximum byte size of a valid `0x5560` payload (header + 96x96 RGBA8888 bitmap).
   */
  inline constexpr std::size_t max_shape_payload_bytes =
    shape_header_bytes + std::size_t {max_dimension} * std::size_t {max_dimension} * 4u;

  static_assert(max_shape_payload_bytes == 36878u, "Max 0x5560 payload must be 36878 bytes");

  /**
   * @brief Parsed `0x5561` (Set Local Cursor Mode) control payload.
   */
  struct mode_request_t {
    bool enabled = false;  ///< Non-zero requests local cursor mode; zero restores video cursor compositing.
    std::uint8_t flags = 0;  ///< Reserved flags byte (currently 0).
  };

  /**
   * @brief Captured cursor state ready for hashing, deduplication, and `0x5560` serialization.
   */
  struct cursor_image_t {
    bool visible = false;  ///< Whether the host cursor is currently visible.
    std::uint16_t width = 0;  ///< Bitmap width in pixels (`<= max_dimension`).
    std::uint16_t height = 0;  ///< Bitmap height in pixels (`<= max_dimension`).
    std::int16_t hotspot_x = 0;  ///< Hotspot X offset from top-left in pixels.
    std::int16_t hotspot_y = 0;  ///< Hotspot Y offset from top-left in pixels.
    std::uint32_t shape_hash = 0;  ///< 32-bit FNV-1a hash of `(width, height, hotspot_x, hotspot_y, rgba)`.
    std::vector<std::uint8_t> rgba;  ///< Straight RGBA8888 pixel bytes (`width * height * 4`).
  };

  /**
   * @brief Mapping between a Windows `OCR_*` system cursor ID and its `HKCU\Control Panel\Cursors` value name.
   */
  struct system_cursor_mapping_t {
    std::uint32_t ocr_id;
    std::wstring_view reg_value;
  };

  /**
   * @brief Standard Windows system cursor IDs paired with their per-user `Control Panel\Cursors` registry names.
   */
  inline constexpr std::array<system_cursor_mapping_t, 16> kSystemCursorMappings {{
    {32512u, L"Arrow"},
    {32513u, L"IBeam"},
    {32514u, L"Wait"},
    {32515u, L"Crosshair"},
    {32516u, L"UpArrow"},
    {32642u, L"SizeNWSE"},
    {32643u, L"SizeNESW"},
    {32644u, L"SizeWE"},
    {32645u, L"SizeNS"},
    {32646u, L"SizeAll"},
    {32648u, L"No"},
    {32649u, L"Hand"},
    {32650u, L"AppStarting"},
    {32651u, L"Help"},
    {32671u, L"Pin"},
    {32672u, L"Person"},
  }};

  /**
   * @brief Return true when an RGBA8888 cursor image contains at least one pixel with non-zero alpha.
   */
  inline bool has_any_visible_alpha(const cursor_image_t &img) noexcept {
    for (std::size_t i = 3; i < img.rgba.size(); i += 4) {
      if (img.rgba[i] != 0u) {
        return true;
      }
    }
    return false;
  }

  /**
   * @brief Check whether a client advertised Velvet local cursor support during RTSP ANNOUNCE.
   */
  inline bool client_supports_local_cursor(std::uint32_t ml_feature_flags) noexcept {
    return (ml_feature_flags & client_feature) != 0u;
  }

  /**
   * @brief Parse a `0x5561` payload (`uint8_t enabled`, `uint8_t flags`).
   */
  inline bool parse_mode_request(std::string_view payload, mode_request_t &out) noexcept {
    if (payload.size() < mode_payload_bytes) {
      return false;
    }

    out.enabled = static_cast<std::uint8_t>(payload[0]) != 0u;
    out.flags = static_cast<std::uint8_t>(payload[1]);
    return true;
  }

  /**
   * @brief Compute the 32-bit FNV-1a hash of `(width, height, hotspotX, hotspotY, rgba)` in Little-Endian order.
   */
  inline std::uint32_t compute_shape_hash(
    std::uint16_t width,
    std::uint16_t height,
    std::int16_t hotspot_x,
    std::int16_t hotspot_y,
    std::span<const std::uint8_t> rgba
  ) noexcept {
    constexpr std::uint32_t offset_basis = 0x811c9dc5u;
    constexpr std::uint32_t prime = 0x01000193u;

    auto update = [](std::uint32_t h, const std::uint8_t *data, std::size_t len) noexcept -> std::uint32_t {
      for (std::size_t i = 0; i < len; ++i) {
        h ^= data[i];
        h *= prime;
      }
      return h;
    };

    const auto hx = static_cast<std::uint16_t>(hotspot_x);
    const auto hy = static_cast<std::uint16_t>(hotspot_y);
    const std::array<std::uint8_t, 8> meta = {
      static_cast<std::uint8_t>(width & 0xFFu),
      static_cast<std::uint8_t>((width >> 8) & 0xFFu),
      static_cast<std::uint8_t>(height & 0xFFu),
      static_cast<std::uint8_t>((height >> 8) & 0xFFu),
      static_cast<std::uint8_t>(hx & 0xFFu),
      static_cast<std::uint8_t>((hx >> 8) & 0xFFu),
      static_cast<std::uint8_t>(hy & 0xFFu),
      static_cast<std::uint8_t>((hy >> 8) & 0xFFu),
    };

    std::uint32_t hash = update(offset_basis, meta.data(), meta.size());
    if (!rgba.empty()) {
      hash = update(hash, rgba.data(), rgba.size());
    }
    return hash;
  }

  /**
   * @brief Add a 1-pixel opaque white outline around marked inverted/XOR cursor pixels on transparent neighbors.
   *
   * Monochrome XOR cursors (such as the Windows I-beam text cursor) consist purely of screen-inverting
   * pixels. Rendering them as opaque black with a 1px opaque white halo ensures crisp legibility on both
   * light and dark backgrounds in straight RGBA8888 without requiring XOR compositing.
   */
  inline void apply_invert_outline(int width, int height, const std::vector<std::uint8_t> &invert_mask, std::vector<std::uint8_t> &rgba) {
    if (width <= 0 || height <= 0) {
      return;
    }

    const std::size_t pixel_count = static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
    if (invert_mask.size() != pixel_count || rgba.size() != pixel_count * 4u) {
      return;
    }

    constexpr std::array<std::pair<int, int>, 4> offsets = {{{-1, 0}, {1, 0}, {0, -1}, {0, 1}}};
    for (int y = 0; y < height; ++y) {
      for (int x = 0; x < width; ++x) {
        if (!invert_mask[static_cast<std::size_t>(y) * static_cast<std::size_t>(width) + static_cast<std::size_t>(x)]) {
          continue;
        }
        for (const auto &[dx, dy] : offsets) {
          const int nx = x + dx;
          const int ny = y + dy;
          if (nx < 0 || nx >= width || ny < 0 || ny >= height) {
            continue;
          }
          const std::size_t nidx = (static_cast<std::size_t>(ny) * static_cast<std::size_t>(width) + static_cast<std::size_t>(nx)) * 4u;
          if (rgba[nidx + 3u] == 0u) {
            rgba[nidx + 0u] = 255u;
            rgba[nidx + 1u] = 255u;
            rgba[nidx + 2u] = 255u;
            rgba[nidx + 3u] = 255u;
          }
        }
      }
    }
  }

  /**
   * @brief Convert Windows monochrome AND/XOR DIB halves (32-bit BGRA rows) into straight RGBA8888.
   */
  inline std::vector<std::uint8_t> convert_monochrome_masks_to_rgba(
    int width,
    int height,
    std::span<const std::uint32_t> and_bgra,
    std::span<const std::uint32_t> xor_bgra
  ) {
    if (width <= 0 || height <= 0) {
      return {};
    }

    const std::size_t pixel_count = static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
    if (and_bgra.size() < pixel_count || xor_bgra.size() < pixel_count) {
      return {};
    }

    std::vector<std::uint8_t> rgba(pixel_count * 4u, 0u);
    std::vector<std::uint8_t> invert_mask(pixel_count, 0u);
    bool has_invert = false;

    for (std::size_t i = 0; i < pixel_count; ++i) {
      const bool and_bit = (and_bgra[i] & 0x00FFFFFFu) != 0u;
      const bool xor_bit = (xor_bgra[i] & 0x00FFFFFFu) != 0u;
      const std::size_t dst = i * 4u;

      if (!and_bit && !xor_bit) {
        // Opaque black
        rgba[dst + 0u] = 0u;
        rgba[dst + 1u] = 0u;
        rgba[dst + 2u] = 0u;
        rgba[dst + 3u] = 255u;
      } else if (!and_bit && xor_bit) {
        // Opaque white
        rgba[dst + 0u] = 255u;
        rgba[dst + 1u] = 255u;
        rgba[dst + 2u] = 255u;
        rgba[dst + 3u] = 255u;
      } else if (and_bit && !xor_bit) {
        // Transparent (leave as 0, 0, 0, 0)
      } else {
        // Inverted screen pixel (e.g. I-beam): opaque black core + 1px white outline
        rgba[dst + 0u] = 0u;
        rgba[dst + 1u] = 0u;
        rgba[dst + 2u] = 0u;
        rgba[dst + 3u] = 255u;
        invert_mask[i] = 1u;
        has_invert = true;
      }
    }

    if (has_invert) {
      apply_invert_outline(width, height, invert_mask, rgba);
    }

    return rgba;
  }

  /**
   * @brief Convert Windows 32-bit BGRA color cursor pixels (and optional AND mask) into straight RGBA8888.
   *
   * Handles both modern 32bpp alpha cursors (any non-zero alpha byte) and legacy/masked color cursors
   * whose alpha channel is entirely zero (using the AND mask to recover opacity and XOR pixels).
   */
  inline std::vector<std::uint8_t> convert_color_bgra_to_rgba(
    int width,
    int height,
    std::span<const std::uint32_t> color_bgra,
    std::span<const std::uint32_t> and_bgra_optional
  ) {
    if (width <= 0 || height <= 0) {
      return {};
    }

    const std::size_t pixel_count = static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
    if (color_bgra.size() < pixel_count) {
      return {};
    }

    bool has_alpha = false;
    for (std::size_t i = 0; i < pixel_count; ++i) {
      if (((color_bgra[i] >> 24) & 0xFFu) != 0u) {
        has_alpha = true;
        break;
      }
    }

    std::vector<std::uint8_t> rgba(pixel_count * 4u, 0u);

    if (has_alpha) {
      for (std::size_t i = 0; i < pixel_count; ++i) {
        const std::uint32_t px = color_bgra[i];
        const std::size_t dst = i * 4u;
        rgba[dst + 0u] = static_cast<std::uint8_t>((px >> 16) & 0xFFu);  // R
        rgba[dst + 1u] = static_cast<std::uint8_t>((px >> 8) & 0xFFu);   // G
        rgba[dst + 2u] = static_cast<std::uint8_t>(px & 0xFFu);          // B
        rgba[dst + 3u] = static_cast<std::uint8_t>((px >> 24) & 0xFFu);  // A
      }
      return rgba;
    }

    const bool has_mask = and_bgra_optional.size() >= pixel_count;
    std::vector<std::uint8_t> invert_mask(pixel_count, 0u);
    bool has_invert = false;

    for (std::size_t i = 0; i < pixel_count; ++i) {
      const std::uint32_t px = color_bgra[i];
      const auto r = static_cast<std::uint8_t>((px >> 16) & 0xFFu);
      const auto g = static_cast<std::uint8_t>((px >> 8) & 0xFFu);
      const auto b = static_cast<std::uint8_t>(px & 0xFFu);
      const std::size_t dst = i * 4u;

      if (has_mask) {
        const bool and_bit = (and_bgra_optional[i] & 0x00FFFFFFu) != 0u;
        if (!and_bit) {
          // Opaque color pixel
          rgba[dst + 0u] = r;
          rgba[dst + 1u] = g;
          rgba[dst + 2u] = b;
          rgba[dst + 3u] = 255u;
        } else if ((r | g | b) == 0u) {
          // Transparent pixel
        } else if (r == 255u && g == 255u && b == 255u) {
          // Pure white XOR invert pixel: render visibly with contrasting outline
          rgba[dst + 0u] = 0u;
          rgba[dst + 1u] = 0u;
          rgba[dst + 2u] = 0u;
          rgba[dst + 3u] = 255u;
          invert_mask[i] = 1u;
          has_invert = true;
        } else {
          // Masked colored XOR pixel: render as opaque color
          rgba[dst + 0u] = r;
          rgba[dst + 1u] = g;
          rgba[dst + 2u] = b;
          rgba[dst + 3u] = 255u;
        }
      } else if ((r | g | b) != 0u) {
        rgba[dst + 0u] = r;
        rgba[dst + 1u] = g;
        rgba[dst + 2u] = b;
        rgba[dst + 3u] = 255u;
      }
    }

    if (has_invert) {
      apply_invert_outline(width, height, invert_mask, rgba);
    }

    return rgba;
  }

  /**
   * @brief Proportionally downscale an RGBA8888 cursor bitmap and its hotspot when either dimension exceeds 96px.
   *
   * Uses premultiplied-alpha box averaging to preserve clean anti-aliased cursor edges without dark halos.
   */
  inline void downscale_if_needed(
    std::uint16_t &width,
    std::uint16_t &height,
    std::int16_t &hotspot_x,
    std::int16_t &hotspot_y,
    std::vector<std::uint8_t> &rgba
  ) {
    if (width == 0u || height == 0u) {
      return;
    }
    if (width <= max_dimension && height <= max_dimension) {
      return;
    }

    const std::uint16_t src_w = width;
    const std::uint16_t src_h = height;
    if (rgba.size() < std::size_t {src_w} * std::size_t {src_h} * 4u) {
      return;
    }

    const double scale = std::min(
      static_cast<double>(max_dimension) / static_cast<double>(src_w),
      static_cast<double>(max_dimension) / static_cast<double>(src_h)
    );

    const auto dst_w = static_cast<std::uint16_t>(
      std::clamp<long>(std::lround(static_cast<double>(src_w) * scale), 1L, static_cast<long>(max_dimension))
    );
    const auto dst_h = static_cast<std::uint16_t>(
      std::clamp<long>(std::lround(static_cast<double>(src_h) * scale), 1L, static_cast<long>(max_dimension))
    );

    std::vector<std::uint8_t> dst(std::size_t {dst_w} * std::size_t {dst_h} * 4u, 0u);

    for (std::uint16_t dy = 0; dy < dst_h; ++dy) {
      const std::uint32_t y0 = (static_cast<std::uint32_t>(dy) * src_h) / dst_h;
      const std::uint32_t y1 = std::max<std::uint32_t>(y0 + 1u, (static_cast<std::uint32_t>(dy + 1u) * src_h) / dst_h);
      const std::uint32_t y_end = std::min<std::uint32_t>(y1, src_h);

      for (std::uint16_t dx = 0; dx < dst_w; ++dx) {
        const std::uint32_t x0 = (static_cast<std::uint32_t>(dx) * src_w) / dst_w;
        const std::uint32_t x1 = std::max<std::uint32_t>(x0 + 1u, (static_cast<std::uint32_t>(dx + 1u) * src_w) / dst_w);
        const std::uint32_t x_end = std::min<std::uint32_t>(x1, src_w);

        std::uint64_t sum_a = 0;
        std::uint64_t sum_r = 0;
        std::uint64_t sum_g = 0;
        std::uint64_t sum_b = 0;
        std::uint64_t count = 0;

        for (std::uint32_t sy = y0; sy < y_end; ++sy) {
          for (std::uint32_t sx = x0; sx < x_end; ++sx) {
            const std::size_t sidx = (std::size_t {sy} * std::size_t {src_w} + std::size_t {sx}) * 4u;
            const std::uint64_t r = rgba[sidx + 0u];
            const std::uint64_t g = rgba[sidx + 1u];
            const std::uint64_t b = rgba[sidx + 2u];
            const std::uint64_t a = rgba[sidx + 3u];
            sum_a += a;
            sum_r += r * a;
            sum_g += g * a;
            sum_b += b * a;
            ++count;
          }
        }

        const std::size_t didx = (std::size_t {dy} * std::size_t {dst_w} + std::size_t {dx}) * 4u;
        if (count > 0 && sum_a > 0) {
          dst[didx + 0u] = static_cast<std::uint8_t>(std::min<std::uint64_t>(255u, (sum_r + sum_a / 2u) / sum_a));
          dst[didx + 1u] = static_cast<std::uint8_t>(std::min<std::uint64_t>(255u, (sum_g + sum_a / 2u) / sum_a));
          dst[didx + 2u] = static_cast<std::uint8_t>(std::min<std::uint64_t>(255u, (sum_b + sum_a / 2u) / sum_a));
          dst[didx + 3u] = static_cast<std::uint8_t>(std::min<std::uint64_t>(255u, (sum_a + count / 2u) / count));
        }
      }
    }

    const auto scaled_hx = static_cast<std::int16_t>(
      std::clamp<long>(
        std::lround(static_cast<double>(hotspot_x) * static_cast<double>(dst_w) / static_cast<double>(src_w)),
        0L,
        static_cast<long>(dst_w - 1u)
      )
    );
    const auto scaled_hy = static_cast<std::int16_t>(
      std::clamp<long>(
        std::lround(static_cast<double>(hotspot_y) * static_cast<double>(dst_h) / static_cast<double>(src_h)),
        0L,
        static_cast<long>(dst_h - 1u)
      )
    );

    width = dst_w;
    height = dst_h;
    hotspot_x = scaled_hx;
    hotspot_y = scaled_hy;
    rgba = std::move(dst);
  }

  /**
   * @brief Serialize a `0x5560` payload in packed Little-Endian wire order.
   *
   * Layout:
   * - `[0]`     `uint8_t flags` (`bit0 = visible`, `bit1 = has_image`)
   * - `[1]`     `uint8_t format` (`0 = RGBA8888`)
   * - `[2..3]`  `uint16_t width` (`0` if `!has_image`, max `96`)
   * - `[4..5]`  `uint16_t height` (`0` if `!has_image`, max `96`)
   * - `[6..7]`  `int16_t hotspotX`
   * - `[8..9]`  `int16_t hotspotY`
   * - `[10..13]` `uint32_t shapeHash`
   * - `[14..]`  `uint8_t pixels[width * height * 4]` (only when `has_image && width > 0 && height > 0`)
   */
  inline std::vector<std::uint8_t> serialize_cursor_shape_payload(
    bool visible,
    bool has_image,
    std::uint16_t width,
    std::uint16_t height,
    std::int16_t hotspot_x,
    std::int16_t hotspot_y,
    std::uint32_t shape_hash,
    std::span<const std::uint8_t> rgba
  ) {
    const bool include_pixels =
      has_image &&
      width > 0u &&
      height > 0u &&
      width <= max_dimension &&
      height <= max_dimension &&
      rgba.size() == std::size_t {width} * std::size_t {height} * 4u;

    const std::uint8_t flags =
      static_cast<std::uint8_t>((visible ? flag_visible : 0u) | (include_pixels ? flag_has_image : 0u));
    const std::uint16_t wire_w = include_pixels ? width : 0u;
    const std::uint16_t wire_h = include_pixels ? height : 0u;
    const auto wire_hx = static_cast<std::uint16_t>(hotspot_x);
    const auto wire_hy = static_cast<std::uint16_t>(hotspot_y);

    std::vector<std::uint8_t> out;
    out.resize(shape_header_bytes + (include_pixels ? rgba.size() : 0u));

    out[0] = flags;
    out[1] = format_rgba8888;
    out[2] = static_cast<std::uint8_t>(wire_w & 0xFFu);
    out[3] = static_cast<std::uint8_t>((wire_w >> 8) & 0xFFu);
    out[4] = static_cast<std::uint8_t>(wire_h & 0xFFu);
    out[5] = static_cast<std::uint8_t>((wire_h >> 8) & 0xFFu);
    out[6] = static_cast<std::uint8_t>(wire_hx & 0xFFu);
    out[7] = static_cast<std::uint8_t>((wire_hx >> 8) & 0xFFu);
    out[8] = static_cast<std::uint8_t>(wire_hy & 0xFFu);
    out[9] = static_cast<std::uint8_t>((wire_hy >> 8) & 0xFFu);
    out[10] = static_cast<std::uint8_t>(shape_hash & 0xFFu);
    out[11] = static_cast<std::uint8_t>((shape_hash >> 8) & 0xFFu);
    out[12] = static_cast<std::uint8_t>((shape_hash >> 16) & 0xFFu);
    out[13] = static_cast<std::uint8_t>((shape_hash >> 24) & 0xFFu);

    if (include_pixels) {
      std::copy(rgba.begin(), rgba.end(), out.begin() + static_cast<std::ptrdiff_t>(shape_header_bytes));
    }

    return out;
  }

  /**
   * @brief Per-session deduplication tracker for outbound `0x5560` cursor shape updates.
   *
   * Ensures updates are transmitted only when cursor visibility or `shapeHash` changes,
   * and uses 14-byte visibility-only packets (`has_image = 0`) when the same cached bitmap
   * transitions between hidden and visible.
   */
  struct session_dedup_state_t {
    bool initialized = false;  ///< Whether at least one `0x5560` update has been sent since local mode was enabled.
    bool last_visible = false;  ///< Last transmitted cursor visibility state.
    bool has_sent_bitmap = false;  ///< Whether the client has received at least one cursor bitmap in this enable cycle.
    std::uint32_t last_bitmap_hash = 0;  ///< FNV-1a hash of the last transmitted bitmap.
    std::int16_t last_hotspot_x = 0;  ///< Hotspot X of the last transmitted bitmap.
    std::int16_t last_hotspot_y = 0;  ///< Hotspot Y of the last transmitted bitmap.

    /**
     * @brief Reset cached state (called on session start/end and on `0x5561` enable/disable).
     */
    void reset() noexcept {
      initialized = false;
      last_visible = false;
      has_sent_bitmap = false;
      last_bitmap_hash = 0;
      last_hotspot_x = 0;
      last_hotspot_y = 0;
    }

    /**
     * @brief Build a `0x5560` payload if `snapshot` differs from the last sent state, or `std::nullopt` if unchanged.
     */
    std::optional<std::vector<std::uint8_t>> build_update_payload(const cursor_image_t &snapshot) {
      const bool has_valid_bitmap =
        snapshot.visible &&
        snapshot.width > 0u &&
        snapshot.height > 0u &&
        snapshot.width <= max_dimension &&
        snapshot.height <= max_dimension &&
        snapshot.rgba.size() == std::size_t {snapshot.width} * std::size_t {snapshot.height} * 4u;

      if (has_valid_bitmap) {
        const bool need_full_image = !initialized || !has_sent_bitmap || snapshot.shape_hash != last_bitmap_hash;
        if (need_full_image) {
          auto payload = serialize_cursor_shape_payload(
            true,
            true,
            snapshot.width,
            snapshot.height,
            snapshot.hotspot_x,
            snapshot.hotspot_y,
            snapshot.shape_hash,
            snapshot.rgba
          );
          initialized = true;
          last_visible = true;
          has_sent_bitmap = true;
          last_bitmap_hash = snapshot.shape_hash;
          last_hotspot_x = snapshot.hotspot_x;
          last_hotspot_y = snapshot.hotspot_y;
          return payload;
        }

        if (!last_visible) {
          // Same bitmap hash as already cached on the client; send a 14-byte visibility-only update.
          auto payload = serialize_cursor_shape_payload(
            true,
            false,
            0u,
            0u,
            last_hotspot_x,
            last_hotspot_y,
            last_bitmap_hash,
            {}
          );
          last_visible = true;
          return payload;
        }

        return std::nullopt;
      }

      // Cursor is hidden (or no valid bitmap is available while visible)
      if (!initialized || last_visible) {
        auto payload = serialize_cursor_shape_payload(
          false,
          false,
          0u,
          0u,
          0,
          0,
          last_bitmap_hash,
          {}
        );
        initialized = true;
        last_visible = false;
        return payload;
      }

      return std::nullopt;
    }
  };

}  // namespace velvet_cursor

#endif  // SRC_VELVET_CURSOR_PROTOCOL_H_
