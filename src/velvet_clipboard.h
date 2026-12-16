/**
 * @file src/velvet_clipboard.h
 * @brief Velvet Clipboard Sync v1 protocol helpers and Windows host clipboard monitor.
 */

#ifndef SRC_VELVET_CLIPBOARD_H_
#define SRC_VELVET_CLIPBOARD_H_

// standard includes
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace velvet_clipboard {

  inline constexpr std::uint32_t host_feature = 0x00040000u;
  inline constexpr std::uint32_t client_feature = 0x00040000u;
  inline constexpr std::uint32_t paste_feature = 0x00080000u;  ///< Clipboard paste capability in both RTSP feature masks.
  inline constexpr std::uint32_t paste_input_magic = 0x00005564u;  ///< Encrypted keyboard input event containing UTF-8 text.
#ifdef _WIN32
  inline constexpr std::uint32_t host_features = host_feature | paste_feature;  ///< Clipboard capabilities supported by the host.
#else
  inline constexpr std::uint32_t host_features = 0u;
#endif
  inline constexpr std::uint16_t packet_type_clipboard_text = 0x5562u;
  inline constexpr std::uint16_t packet_type_set_clipboard_sync_mode = 0x5563u;

  inline constexpr std::uint8_t protocol_version = 1u;
  inline constexpr std::uint8_t format_utf8 = 0u;
  inline constexpr std::uint8_t flag_truncated = 0x01u;
  inline constexpr std::size_t mode_payload_bytes = 2u;
  inline constexpr std::size_t header_bytes = 8u;
  inline constexpr std::size_t max_text_bytes = 32768u;
  inline constexpr std::size_t max_payload_bytes = header_bytes + max_text_bytes;

  static_assert(max_payload_bytes == 32776u, "Max 0x5562 payload must be 32776 bytes");

  struct mode_request_t {
    bool enabled = false;
    std::uint8_t flags = 0;
  };

  struct clipboard_snapshot_t {
    std::string utf8_text;
    bool truncated = false;
  };

  inline bool client_supports_clipboard_sync(std::uint32_t ml_feature_flags) noexcept {
    return (ml_feature_flags & client_feature) != 0u;
  }

  inline bool parse_mode_request(std::string_view payload, mode_request_t &out) noexcept {
    if (payload.size() < mode_payload_bytes) {
      return false;
    }
    out.enabled = static_cast<std::uint8_t>(payload[0]) != 0u;
    out.flags = static_cast<std::uint8_t>(payload[1]);
    return true;
  }

  /**
   * @brief Truncates UTF-8 text so it fits within `max_bytes` without splitting multi-byte code points.
   */
  inline std::string truncate_utf8_to_limit(std::string_view utf8, std::size_t max_bytes, bool &out_truncated) {
    if (utf8.size() <= max_bytes) {
      out_truncated = false;
      return std::string {utf8};
    }

    out_truncated = true;
    std::size_t cut = max_bytes;
    while (cut > 0 && (static_cast<unsigned char>(utf8[cut]) & 0xC0u) == 0x80u) {
      --cut;
    }
    return std::string {utf8.substr(0, cut)};
  }

  /**
   * @brief Serializes an `0x5562` clipboard text payload in packed Little-Endian format.
   */
  inline std::vector<std::uint8_t> serialize_clipboard_text_payload(std::string_view utf8_text, bool truncated = false) {
    bool extra_truncated = false;
    const std::string bounded = truncate_utf8_to_limit(utf8_text, max_text_bytes, extra_truncated);
    const std::uint8_t wire_flags = (truncated || extra_truncated) ? flag_truncated : 0u;
    const auto text_len = static_cast<std::uint32_t>(bounded.size());

    std::vector<std::uint8_t> payload;
    payload.reserve(header_bytes + bounded.size());
    payload.push_back(protocol_version);
    payload.push_back(format_utf8);
    payload.push_back(wire_flags);
    payload.push_back(0u);
    payload.push_back(static_cast<std::uint8_t>(text_len & 0xFFu));
    payload.push_back(static_cast<std::uint8_t>((text_len >> 8) & 0xFFu));
    payload.push_back(static_cast<std::uint8_t>((text_len >> 16) & 0xFFu));
    payload.push_back(static_cast<std::uint8_t>((text_len >> 24) & 0xFFu));
    payload.insert(payload.end(), bounded.begin(), bounded.end());
    return payload;
  }

  /**
   * @brief Validate the wire size and C-string safety of client clipboard text.
   * @param text UTF-8 bytes sent by the client.
   * @return True if the text fits the packet limit and contains no null bytes.
   */
  inline bool valid_paste_text(std::string_view text) noexcept {
    return !text.empty() && text.size() <= max_text_bytes && text.find('\0') == std::string_view::npos;
  }

  /**
   * @brief Write UTF-8 client text into the active Windows session clipboard.
   * @param text UTF-8 clipboard text with no null bytes.
   * @return True after publishing the clipboard data and closing the clipboard.
   */
  bool write_client_text(std::string_view text);

  void acquire_clipboard_sync();
  void release_clipboard_sync();
  std::uint64_t current_sequence() noexcept;
  std::shared_ptr<const clipboard_snapshot_t> latest_snapshot();
  void shutdown();

}  // namespace velvet_clipboard

#endif  // SRC_VELVET_CLIPBOARD_H_
