/**
 * @file src/velvet_multitouch.h
 * @brief Velvet Multi-Touch Frame v1 protocol decoding, validation, and session state filtering.
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <unordered_map>
#include <vector>

namespace velvet_multitouch {

  inline constexpr std::uint32_t host_feature = 0x00020000U;
  inline constexpr std::uint32_t client_feature = 0x00020000U;
  inline constexpr std::uint32_t packet_magic = 0x55000060U;
  inline constexpr std::uint8_t protocol_version = 1;
  inline constexpr std::uint8_t max_contacts = 10;
  inline constexpr std::uint8_t max_frames_per_packet = 3;
  inline constexpr std::size_t max_packet_size = 1024;
  inline constexpr std::size_t max_queued_packets = 64;

  enum class frame_kind_e : std::uint8_t {
    move = 1,
    transition = 2,
    cancel_all = 3,
  };

  inline constexpr std::uint8_t contact_state_down = 0x01;
  inline constexpr std::uint8_t contact_state_move = 0x02;
  inline constexpr std::uint8_t contact_state_up = 0x04;
  inline constexpr std::uint8_t contact_state_cancel = 0x08;
  inline constexpr std::uint8_t contact_state_hover = 0x10;
  inline constexpr std::uint8_t contact_state_hover_leave = 0x20;
  inline constexpr std::uint8_t contact_state_mask = 0x3F;
  inline constexpr std::uint8_t contact_flag_has_pressure = 0x40;
  inline constexpr std::uint8_t contact_flag_has_area = 0x80;
  inline constexpr std::uint16_t rotation_unknown = 0xFFFF;

  struct decoded_contact_t {
    std::uint32_t pointer_id {};
    std::uint8_t state {};
    std::uint16_t rotation {rotation_unknown};
    float x {};
    float y {};
    float pressure_or_distance {};
    float contact_area_major {};
    float contact_area_minor {};
  };

  struct decoded_frame_t {
    frame_kind_e kind {frame_kind_e::move};
    std::uint32_t sequence {};
    std::uint32_t generation {};
    std::uint32_t timestamp_us {};
    std::vector<decoded_contact_t> contacts;
  };

  bool is_sequence_newer(std::uint32_t candidate, std::uint32_t reference);
  bool validate_packet(std::span<const std::uint8_t> packet, std::uint32_t declared_size);
  bool is_move_only_packet(std::span<const std::uint8_t> packet);
  bool decode_packet(std::span<const std::uint8_t> packet, std::vector<decoded_frame_t> &out_frames);

  class session_state_t {
  public:
    void reset();
    std::vector<decoded_frame_t> accept_packet(std::span<const std::uint8_t> packet);

    [[nodiscard]] std::size_t active_contact_count() const {
      return active_contacts_.size();
    }

  private:
    bool has_sequence_ {false};
    std::uint32_t last_sequence_ {0};
    bool generation_initialized_ {false};
    std::uint32_t current_generation_ {0};
    std::unordered_map<std::uint32_t, bool> active_contacts_;
  };

}  // namespace velvet_multitouch
