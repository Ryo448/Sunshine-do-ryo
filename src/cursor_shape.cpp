/**
 * @file src/cursor_shape.cpp
 * @brief Definitions for Velvet Local Cursor Protocol shape capture and wire serialization.
 */

// standard includes
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <utility>

// local includes
#include "cursor_shape.h"
#include "utility.h"

#ifdef _WIN32
  // platform includes
  #include "platform/windows/misc.h"
#endif

namespace cursor_shape {
  namespace {
    /**
     * @brief Add a crisp white outline around inverted XOR cursor pixels on adjacent transparent pixels.
     *
     * @param rgba Straight RGBA8888 pixel buffer to update in place.
     * @param inverted_mask Boolean mask indicating which pixels were produced from XOR-invert semantics.
     * @param width Cursor width in pixels.
     * @param height Cursor height in pixels.
     */
    void apply_inverted_outline_halo(
      std::vector<std::uint8_t> &rgba,
      const std::vector<std::uint8_t> &inverted_mask,
      std::uint32_t width,
      std::uint32_t height
    ) {
      constexpr std::int32_t dx[4] = {-1, 1, 0, 0};
      constexpr std::int32_t dy[4] = {0, 0, -1, 1};

      for (std::uint32_t y = 0; y < height; ++y) {
        for (std::uint32_t x = 0; x < width; ++x) {
          const std::size_t idx = static_cast<std::size_t>(y) * width + x;
          if (rgba[idx * 4u + 3u] != 0u) {
            continue;
          }

          bool touches_inverted = false;
          for (int n = 0; n < 4; ++n) {
            const std::int64_t nx = static_cast<std::int64_t>(x) + dx[n];
            const std::int64_t ny = static_cast<std::int64_t>(y) + dy[n];
            if (nx >= 0 && ny >= 0 && nx < static_cast<std::int64_t>(width) && ny < static_cast<std::int64_t>(height)) {
              const std::size_t nidx = static_cast<std::size_t>(ny) * width + static_cast<std::size_t>(nx);
              if (inverted_mask[nidx] != 0u) {
                touches_inverted = true;
                break;
              }
            }
          }

          if (touches_inverted) {
            rgba[idx * 4u + 0u] = 255u;
            rgba[idx * 4u + 1u] = 255u;
            rgba[idx * 4u + 2u] = 255u;
            rgba[idx * 4u + 3u] = 255u;
          }
        }
      }
    }

    /**
     * @brief Downscale an RGBA8888 cursor image using premultiplied-alpha box filtering.
     *
     * @param src Source straight RGBA8888 pixel buffer.
     * @param src_w Source width in pixels.
     * @param src_h Source height in pixels.
     * @param dst_w Target width in pixels.
     * @param dst_h Target height in pixels.
     * @return Downscaled straight RGBA8888 pixel buffer.
     */
    std::vector<std::uint8_t> downscale_rgba_box(
      std::span<const std::uint8_t> src,
      std::uint32_t src_w,
      std::uint32_t src_h,
      std::uint16_t dst_w,
      std::uint16_t dst_h
    ) {
      std::vector<std::uint8_t> dst(static_cast<std::size_t>(dst_w) * dst_h * 4u, 0u);
      const double scale_x = static_cast<double>(src_w) / static_cast<double>(dst_w);
      const double scale_y = static_cast<double>(src_h) / static_cast<double>(dst_h);

      for (std::uint16_t dy = 0; dy < dst_h; ++dy) {
        const double sy0 = static_cast<double>(dy) * scale_y;
        const double sy1 = static_cast<double>(dy + 1u) * scale_y;
        const auto iy0 = static_cast<std::uint32_t>(std::floor(sy0));
        const auto iy1 = std::min<std::uint32_t>(src_h, std::max<std::uint32_t>(iy0 + 1u, static_cast<std::uint32_t>(std::ceil(sy1))));

        for (std::uint16_t dx = 0; dx < dst_w; ++dx) {
          const double sx0 = static_cast<double>(dx) * scale_x;
          const double sx1 = static_cast<double>(dx + 1u) * scale_x;
          const auto ix0 = static_cast<std::uint32_t>(std::floor(sx0));
          const auto ix1 = std::min<std::uint32_t>(src_w, std::max<std::uint32_t>(ix0 + 1u, static_cast<std::uint32_t>(std::ceil(sx1))));

          double r_sum = 0.0;
          double g_sum = 0.0;
          double b_sum = 0.0;
          double a_sum = 0.0;
          double weight_sum = 0.0;

          for (std::uint32_t sy = iy0; sy < iy1; ++sy) {
            const double wy = std::min(sy1, static_cast<double>(sy + 1u)) - std::max(sy0, static_cast<double>(sy));
            if (wy <= 0.0) {
              continue;
            }
            for (std::uint32_t sx = ix0; sx < ix1; ++sx) {
              const double wx = std::min(sx1, static_cast<double>(sx + 1u)) - std::max(sx0, static_cast<double>(sx));
              if (wx <= 0.0) {
                continue;
              }
              const double w = wx * wy;
              const std::size_t sidx = (static_cast<std::size_t>(sy) * src_w + sx) * 4u;
              const double a = static_cast<double>(src[sidx + 3u]) / 255.0;
              const double wa = w * a;

              r_sum += static_cast<double>(src[sidx + 0u]) * wa;
              g_sum += static_cast<double>(src[sidx + 1u]) * wa;
              b_sum += static_cast<double>(src[sidx + 2u]) * wa;
              a_sum += wa;
              weight_sum += w;
            }
          }

          const std::size_t didx = (static_cast<std::size_t>(dy) * dst_w + dx) * 4u;
          if (weight_sum > 0.0 && a_sum > 0.0) {
            const double out_a = std::clamp((a_sum / weight_sum) * 255.0, 0.0, 255.0);
            const double out_r = std::clamp(r_sum / a_sum, 0.0, 255.0);
            const double out_g = std::clamp(g_sum / a_sum, 0.0, 255.0);
            const double out_b = std::clamp(b_sum / a_sum, 0.0, 255.0);

            dst[didx + 0u] = static_cast<std::uint8_t>(std::lround(out_r));
            dst[didx + 1u] = static_cast<std::uint8_t>(std::lround(out_g));
            dst[didx + 2u] = static_cast<std::uint8_t>(std::lround(out_b));
            dst[didx + 3u] = static_cast<std::uint8_t>(std::lround(out_a));
          }
        }
      }

      return dst;
    }
  }  // namespace

  void cursor_shape_tracker_t::reset() {
    has_sent = false;
    last_visible = false;
    has_cached_bitmap = false;
    last_shape_hash = 0u;
    last_cursor_handle = 0u;
    last_extract_time = {};
    cached_shape.reset();
  }

  std::optional<std::vector<std::uint8_t>> cursor_shape_tracker_t::build_update_payload(const cursor_shape_t &shape, bool force_full) {
    if (!shape.visible) {
      if (!force_full && has_sent && !last_visible) {
        return std::nullopt;
      }

      cursor_shape_t hidden {};
      hidden.visible = false;
      has_sent = true;
      last_visible = false;
      return serialize_cursor_shape_payload(hidden, false);
    }

    const bool has_valid_pixels =
      shape.width > 0u &&
      shape.height > 0u &&
      shape.width <= MAX_CURSOR_DIMENSION &&
      shape.height <= MAX_CURSOR_DIMENSION &&
      shape.rgba.size() == static_cast<std::size_t>(shape.width) * shape.height * 4u;

    if (!has_valid_pixels) {
      if (!force_full && has_sent && last_visible) {
        return std::nullopt;
      }

      cursor_shape_t visible_only {};
      visible_only.visible = true;
      visible_only.hotspot_x = shape.hotspot_x;
      visible_only.hotspot_y = shape.hotspot_y;
      visible_only.shape_hash = has_cached_bitmap ? last_shape_hash : 0u;
      has_sent = true;
      last_visible = true;
      return serialize_cursor_shape_payload(visible_only, false);
    }

    const bool shape_changed = !has_cached_bitmap || shape.shape_hash != last_shape_hash;
    if (force_full || !has_sent || shape_changed) {
      has_sent = true;
      last_visible = true;
      has_cached_bitmap = true;
      last_shape_hash = shape.shape_hash;
      return serialize_cursor_shape_payload(shape, true);
    }

    if (!last_visible) {
      has_sent = true;
      last_visible = true;
      return serialize_cursor_shape_payload(shape, false);
    }

    return std::nullopt;
  }

  std::uint32_t compute_cursor_shape_hash(
    std::uint16_t width,
    std::uint16_t height,
    std::int16_t hotspot_x,
    std::int16_t hotspot_y,
    std::span<const std::uint8_t> rgba
  ) {
    std::uint32_t hash = 2166136261u;
    const auto mix_byte = [&hash](std::uint8_t byte) {
      hash ^= byte;
      hash *= 16777619u;
    };
    const auto mix_u16_le = [&mix_byte](std::uint16_t value) {
      mix_byte(static_cast<std::uint8_t>(value & 0xFFu));
      mix_byte(static_cast<std::uint8_t>((value >> 8u) & 0xFFu));
    };

    mix_u16_le(width);
    mix_u16_le(height);
    mix_u16_le(static_cast<std::uint16_t>(hotspot_x));
    mix_u16_le(static_cast<std::uint16_t>(hotspot_y));
    for (const std::uint8_t byte : rgba) {
      mix_byte(byte);
    }
    return hash;
  }

  std::vector<std::uint8_t> convert_color_bgra_to_rgba(
    std::uint32_t width,
    std::uint32_t height,
    std::span<const std::uint8_t> color_bgra,
    std::span<const std::uint8_t> mask_bgra
  ) {
    const std::size_t pixel_count = static_cast<std::size_t>(width) * height;
    if (pixel_count == 0u || color_bgra.size() < pixel_count * 4u) {
      return {};
    }

    std::vector<std::uint8_t> rgba(pixel_count * 4u, 0u);
    bool has_any_alpha = false;
    for (std::size_t i = 0; i < pixel_count; ++i) {
      if (color_bgra[i * 4u + 3u] != 0u) {
        has_any_alpha = true;
        break;
      }
    }

    if (has_any_alpha) {
      for (std::size_t i = 0; i < pixel_count; ++i) {
        rgba[i * 4u + 0u] = color_bgra[i * 4u + 2u];
        rgba[i * 4u + 1u] = color_bgra[i * 4u + 1u];
        rgba[i * 4u + 2u] = color_bgra[i * 4u + 0u];
        rgba[i * 4u + 3u] = color_bgra[i * 4u + 3u];
      }
      return rgba;
    }

    const bool has_mask = mask_bgra.size() >= pixel_count * 4u;
    std::vector<std::uint8_t> inverted_mask(pixel_count, 0u);
    bool has_inverted = false;

    for (std::size_t i = 0; i < pixel_count; ++i) {
      const std::uint8_t b = color_bgra[i * 4u + 0u];
      const std::uint8_t g = color_bgra[i * 4u + 1u];
      const std::uint8_t r = color_bgra[i * 4u + 2u];
      const bool mask_transparent = has_mask ? (mask_bgra[i * 4u + 0u] != 0u) : false;

      if (!mask_transparent) {
        if (has_mask || r != 0u || g != 0u || b != 0u) {
          rgba[i * 4u + 0u] = r;
          rgba[i * 4u + 1u] = g;
          rgba[i * 4u + 2u] = b;
          rgba[i * 4u + 3u] = 255u;
        }
      } else if (r != 0u || g != 0u || b != 0u) {
        // Masked color XOR pixel: render visibly (dark + halo for pure white invert, or opaque color).
        if (r == 255u && g == 255u && b == 255u) {
          rgba[i * 4u + 0u] = 0u;
          rgba[i * 4u + 1u] = 0u;
          rgba[i * 4u + 2u] = 0u;
          rgba[i * 4u + 3u] = 255u;
          inverted_mask[i] = 1u;
          has_inverted = true;
        } else {
          rgba[i * 4u + 0u] = r;
          rgba[i * 4u + 1u] = g;
          rgba[i * 4u + 2u] = b;
          rgba[i * 4u + 3u] = 255u;
        }
      }
    }

    if (has_inverted) {
      apply_inverted_outline_halo(rgba, inverted_mask, width, height);
    }

    return rgba;
  }

  std::vector<std::uint8_t> convert_monochrome_mask_to_rgba(
    std::uint32_t width,
    std::uint32_t height,
    std::span<const std::uint8_t> and_mask_bgra,
    std::span<const std::uint8_t> xor_mask_bgra
  ) {
    const std::size_t pixel_count = static_cast<std::size_t>(width) * height;
    if (pixel_count == 0u || and_mask_bgra.size() < pixel_count * 4u || xor_mask_bgra.size() < pixel_count * 4u) {
      return {};
    }

    std::vector<std::uint8_t> rgba(pixel_count * 4u, 0u);
    std::vector<std::uint8_t> inverted_mask(pixel_count, 0u);
    bool has_inverted = false;

    for (std::size_t i = 0; i < pixel_count; ++i) {
      const bool and_bit = and_mask_bgra[i * 4u + 0u] != 0u;
      const bool xor_bit = xor_mask_bgra[i * 4u + 0u] != 0u;

      if (!and_bit && !xor_bit) {
        // Opaque black
        rgba[i * 4u + 0u] = 0u;
        rgba[i * 4u + 1u] = 0u;
        rgba[i * 4u + 2u] = 0u;
        rgba[i * 4u + 3u] = 255u;
      } else if (!and_bit && xor_bit) {
        // Opaque white
        rgba[i * 4u + 0u] = 255u;
        rgba[i * 4u + 1u] = 255u;
        rgba[i * 4u + 2u] = 255u;
        rgba[i * 4u + 3u] = 255u;
      } else if (and_bit && xor_bit) {
        // Inverted XOR pixel (e.g. Windows I-beam): dark foreground + white outline halo
        rgba[i * 4u + 0u] = 0u;
        rgba[i * 4u + 1u] = 0u;
        rgba[i * 4u + 2u] = 0u;
        rgba[i * 4u + 3u] = 255u;
        inverted_mask[i] = 1u;
        has_inverted = true;
      }
      // and_bit && !xor_bit remains transparent (0, 0, 0, 0)
    }

    if (has_inverted) {
      apply_inverted_outline_halo(rgba, inverted_mask, width, height);
    }

    return rgba;
  }

  cursor_shape_t normalize_and_downscale_cursor(
    std::uint32_t src_w,
    std::uint32_t src_h,
    std::int32_t hotspot_x,
    std::int32_t hotspot_y,
    std::vector<std::uint8_t> rgba
  ) {
    cursor_shape_t result {};
    if (src_w == 0u || src_h == 0u || rgba.size() != static_cast<std::size_t>(src_w) * src_h * 4u) {
      return result;
    }

    result.visible = true;

    std::uint16_t dst_w = 0u;
    std::uint16_t dst_h = 0u;
    std::int32_t scaled_hx = hotspot_x;
    std::int32_t scaled_hy = hotspot_y;

    if (src_w > MAX_CURSOR_DIMENSION || src_h > MAX_CURSOR_DIMENSION) {
      const double scale = std::min(
        static_cast<double>(MAX_CURSOR_DIMENSION) / static_cast<double>(src_w),
        static_cast<double>(MAX_CURSOR_DIMENSION) / static_cast<double>(src_h)
      );
      dst_w = static_cast<std::uint16_t>(std::clamp<long>(
        std::lround(static_cast<double>(src_w) * scale),
        1L,
        static_cast<long>(MAX_CURSOR_DIMENSION)
      ));
      dst_h = static_cast<std::uint16_t>(std::clamp<long>(
        std::lround(static_cast<double>(src_h) * scale),
        1L,
        static_cast<long>(MAX_CURSOR_DIMENSION)
      ));

      scaled_hx = static_cast<std::int32_t>(std::lround(
        static_cast<double>(hotspot_x) * (static_cast<double>(dst_w) / static_cast<double>(src_w))
      ));
      scaled_hy = static_cast<std::int32_t>(std::lround(
        static_cast<double>(hotspot_y) * (static_cast<double>(dst_h) / static_cast<double>(src_h))
      ));

      if (hotspot_x >= 0 && hotspot_x < static_cast<std::int32_t>(src_w)) {
        scaled_hx = std::clamp<std::int32_t>(scaled_hx, 0, static_cast<std::int32_t>(dst_w) - 1);
      }
      if (hotspot_y >= 0 && hotspot_y < static_cast<std::int32_t>(src_h)) {
        scaled_hy = std::clamp<std::int32_t>(scaled_hy, 0, static_cast<std::int32_t>(dst_h) - 1);
      }

      result.rgba = downscale_rgba_box(rgba, src_w, src_h, dst_w, dst_h);
    } else {
      dst_w = static_cast<std::uint16_t>(src_w);
      dst_h = static_cast<std::uint16_t>(src_h);
      result.rgba = std::move(rgba);
    }

    result.width = dst_w;
    result.height = dst_h;
    result.hotspot_x = static_cast<std::int16_t>(std::clamp<std::int32_t>(
      scaled_hx,
      std::numeric_limits<std::int16_t>::min(),
      std::numeric_limits<std::int16_t>::max()
    ));
    result.hotspot_y = static_cast<std::int16_t>(std::clamp<std::int32_t>(
      scaled_hy,
      std::numeric_limits<std::int16_t>::min(),
      std::numeric_limits<std::int16_t>::max()
    ));
    result.shape_hash = compute_cursor_shape_hash(result.width, result.height, result.hotspot_x, result.hotspot_y, result.rgba);

    return result;
  }

  std::vector<std::uint8_t> serialize_cursor_shape_payload(const cursor_shape_t &shape, bool include_image) {
    const bool emit_image =
      include_image &&
      shape.visible &&
      shape.width > 0u &&
      shape.height > 0u &&
      shape.width <= MAX_CURSOR_DIMENSION &&
      shape.height <= MAX_CURSOR_DIMENSION &&
      shape.rgba.size() == static_cast<std::size_t>(shape.width) * shape.height * 4u;

    cursor_shape_payload_header_t header {};
    header.flags = (shape.visible ? CURSOR_FLAG_VISIBLE : 0u) | (emit_image ? CURSOR_FLAG_HAS_IMAGE : 0u);
    header.format = CURSOR_FORMAT_RGBA8888;
    header.width = util::endian::little<std::uint16_t>(emit_image ? shape.width : static_cast<std::uint16_t>(0u));
    header.height = util::endian::little<std::uint16_t>(emit_image ? shape.height : static_cast<std::uint16_t>(0u));
    header.hotspot_x = util::endian::little<std::int16_t>(shape.visible ? shape.hotspot_x : static_cast<std::int16_t>(0));
    header.hotspot_y = util::endian::little<std::int16_t>(shape.visible ? shape.hotspot_y : static_cast<std::int16_t>(0));
    header.shape_hash = util::endian::little<std::uint32_t>(shape.visible ? shape.shape_hash : 0u);

    const std::size_t pixel_bytes = emit_image ? shape.rgba.size() : 0u;
    std::vector<std::uint8_t> payload(CURSOR_SHAPE_HEADER_SIZE + pixel_bytes);
    std::memcpy(payload.data(), &header, CURSOR_SHAPE_HEADER_SIZE);
    if (emit_image) {
      std::memcpy(payload.data() + CURSOR_SHAPE_HEADER_SIZE, shape.rgba.data(), pixel_bytes);
    }

    return payload;
  }

  std::optional<cursor_shape_t> capture_cursor_shape(cursor_shape_tracker_t &tracker, bool force_refresh) {
#ifdef _WIN32
    using namespace std::chrono_literals;

    CURSORINFO ci {};
    ci.cbSize = sizeof(ci);
    if (!GetCursorInfo(&ci)) {
      const auto now = std::chrono::steady_clock::now();
      if (tracker.last_desktop_sync_time == std::chrono::steady_clock::time_point {} || now - tracker.last_desktop_sync_time >= 1s) {
        tracker.last_desktop_sync_time = now;
        platf::syncThreadDesktop();
      }
      if (!GetCursorInfo(&ci)) {
        return std::nullopt;
      }
    }

    if ((ci.flags & CURSOR_SHOWING) == 0u || ci.hCursor == nullptr) {
      tracker.last_cursor_handle = 0u;
      cursor_shape_t hidden {};
      hidden.visible = false;
      return hidden;
    }

    const auto now = std::chrono::steady_clock::now();
    const auto handle_value = reinterpret_cast<std::uintptr_t>(ci.hCursor);
    if (
      !force_refresh &&
      handle_value == tracker.last_cursor_handle &&
      tracker.cached_shape.has_value() &&
      tracker.cached_shape->visible &&
      now - tracker.last_extract_time < 500ms
    ) {
      return tracker.cached_shape;
    }

    ICONINFO icon_info {};
    if (!GetIconInfo(ci.hCursor, &icon_info)) {
      return std::nullopt;
    }
    auto icon_cleanup = util::fail_guard([&icon_info]() {
      if (icon_info.hbmMask) {
        DeleteObject(icon_info.hbmMask);
      }
      if (icon_info.hbmColor) {
        DeleteObject(icon_info.hbmColor);
      }
    });

    HDC hdc = CreateCompatibleDC(nullptr);
    if (!hdc) {
      return std::nullopt;
    }
    auto dc_cleanup = util::fail_guard([hdc]() {
      DeleteDC(hdc);
    });

    auto read_bitmap_bgra = [hdc](HBITMAP bitmap, std::uint32_t width, std::uint32_t height) -> std::vector<std::uint8_t> {
      if (!bitmap || width == 0u || height == 0u) {
        return {};
      }
      BITMAPINFO bmi {};
      bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
      bmi.bmiHeader.biWidth = static_cast<LONG>(width);
      bmi.bmiHeader.biHeight = -static_cast<LONG>(height);  // Top-down DIB
      bmi.bmiHeader.biPlanes = 1;
      bmi.bmiHeader.biBitCount = 32;
      bmi.bmiHeader.biCompression = BI_RGB;

      std::vector<std::uint8_t> buffer(static_cast<std::size_t>(width) * height * 4u);
      if (GetDIBits(hdc, bitmap, 0u, height, buffer.data(), &bmi, DIB_RGB_COLORS) == 0) {
        return {};
      }
      return buffer;
    };

    std::uint32_t src_w = 0u;
    std::uint32_t src_h = 0u;
    std::vector<std::uint8_t> rgba;

    if (icon_info.hbmColor != nullptr) {
      BITMAP bmp_color {};
      if (GetObject(icon_info.hbmColor, sizeof(BITMAP), &bmp_color) == 0 || bmp_color.bmWidth <= 0 || bmp_color.bmHeight == 0) {
        return std::nullopt;
      }
      src_w = static_cast<std::uint32_t>(bmp_color.bmWidth);
      src_h = static_cast<std::uint32_t>(std::abs(bmp_color.bmHeight));

      const auto color_bgra = read_bitmap_bgra(icon_info.hbmColor, src_w, src_h);
      if (color_bgra.empty()) {
        return std::nullopt;
      }

      std::vector<std::uint8_t> mask_bgra;
      if (icon_info.hbmMask != nullptr) {
        BITMAP bmp_mask {};
        if (GetObject(icon_info.hbmMask, sizeof(BITMAP), &bmp_mask) != 0 &&
            static_cast<std::uint32_t>(bmp_mask.bmWidth) == src_w &&
            static_cast<std::uint32_t>(std::abs(bmp_mask.bmHeight)) >= src_h) {
          mask_bgra = read_bitmap_bgra(icon_info.hbmMask, src_w, src_h);
        }
      }

      rgba = convert_color_bgra_to_rgba(src_w, src_h, color_bgra, mask_bgra);
    } else if (icon_info.hbmMask != nullptr) {
      BITMAP bmp_mask {};
      if (GetObject(icon_info.hbmMask, sizeof(BITMAP), &bmp_mask) == 0 || bmp_mask.bmWidth <= 0) {
        return std::nullopt;
      }
      const auto mask_total_h = static_cast<std::uint32_t>(std::abs(bmp_mask.bmHeight));
      if (mask_total_h < 2u || (mask_total_h % 2u) != 0u) {
        return std::nullopt;
      }
      src_w = static_cast<std::uint32_t>(bmp_mask.bmWidth);
      src_h = mask_total_h / 2u;

      const auto mask_bgra = read_bitmap_bgra(icon_info.hbmMask, src_w, mask_total_h);
      const std::size_t plane_bytes = static_cast<std::size_t>(src_w) * src_h * 4u;
      if (mask_bgra.size() < plane_bytes * 2u) {
        return std::nullopt;
      }

      const std::span<const std::uint8_t> and_plane {mask_bgra.data(), plane_bytes};
      const std::span<const std::uint8_t> xor_plane {mask_bgra.data() + plane_bytes, plane_bytes};
      rgba = convert_monochrome_mask_to_rgba(src_w, src_h, and_plane, xor_plane);
    } else {
      return std::nullopt;
    }

    if (rgba.empty()) {
      return std::nullopt;
    }

    auto shape = normalize_and_downscale_cursor(
      src_w,
      src_h,
      static_cast<std::int32_t>(icon_info.xHotspot),
      static_cast<std::int32_t>(icon_info.yHotspot),
      std::move(rgba)
    );
    if (!shape.visible) {
      return std::nullopt;
    }

    tracker.last_cursor_handle = handle_value;
    tracker.last_extract_time = now;
    tracker.cached_shape = shape;
    return shape;
#else
    (void) tracker;
    (void) force_refresh;
    return std::nullopt;
#endif
  }
}  // namespace cursor_shape
