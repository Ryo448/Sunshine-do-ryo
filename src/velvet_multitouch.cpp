/**
 * @file src/velvet_multitouch.cpp
 * @brief Velvet Multi-Touch Frame v1 protocol decoding, validation, and session state filtering.
 */
#include "src/velvet_multitouch.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>

namespace velvet_multitouch {
  namespace {
    struct wire_input_header_t {
      std::uint32_t size_be;
      std::uint32_t magic_le;
    };

    struct wire_packet_header_t {
      std::uint8_t version;
      std::uint8_t frame_count;
      std::uint16_t flags;
    };

    struct wire_frame_header_t {
      std::uint8_t kind;
      std::uint8_t contact_count;
      std::uint16_t reserved;
      std::uint32_t sequence;
      std::uint32_t generation;
      std::uint32_t timestamp_us;
    };

    struct wire_contact_t {
      std::uint32_t pointer_id;
      std::uint8_t state;
      std::uint8_t reserved;
      std::uint16_t rotation;
      std::uint8_t x[4];
      std::uint8_t y[4];
      std::uint8_t pressure_or_distance[4];
      std::uint8_t contact_area_major[4];
      std::uint8_t contact_area_minor[4];
    };

    static_assert(sizeof(wire_input_header_t) == 8);
    static_assert(sizeof(wire_packet_header_t) == 4);
    static_assert(sizeof(wire_frame_header_t) == 16);
    static_assert(sizeof(wire_contact_t) == 28);

    template<typename T>
    T load_le(const std::uint8_t *src) {
      T val {};
      std::memcpy(&val, src, sizeof(T));
      if constexpr (std::endian::native == std::endian::big) {
        if constexpr (sizeof(T) == 2) {
          val = static_cast<T>((val >> 8) | (val << 8));
        } else if constexpr (sizeof(T) == 4) {
          const auto u = static_cast<std::uint32_t>(val);
          const auto swapped = ((u & 0x000000FFU) << 24) |
                               ((u & 0x0000FF00U) << 8) |
                               ((u & 0x00FF0000U) >> 8) |
                               ((u & 0xFF000000U) >> 24);
          std::memcpy(&val, &swapped, sizeof(T));
        }
      }
      return val;
    }

    bool valid_unit_float(const std::uint8_t *src, float &out_val) {
      const auto bits = load_le<std::uint32_t>(src);
      out_val = std::bit_cast<float>(bits);
      return std::isfinite(out_val) && out_val >= 0.0f && out_val <= 1.0f;
    }

    bool valid_primary_state(std::uint8_t state, std::uint8_t &primary_out) {
      primary_out = state & contact_state_mask;
      if (std::popcount(primary_out) != 1) {
        return false;
      }
      return primary_out == contact_state_down ||
             primary_out == contact_state_move ||
             primary_out == contact_state_up ||
             primary_out == contact_state_cancel ||
             primary_out == contact_state_hover ||
             primary_out == contact_state_hover_leave;
    }

    bool decode_and_validate_impl(std::span<const std::uint8_t> packet, std::vector<decoded_frame_t> *out_frames) {
      if (packet.size() < sizeof(wire_input_header_t) + sizeof(wire_packet_header_t) ||
          packet.size() > max_packet_size) {
        return false;
      }

      const auto magic = load_le<std::uint32_t>(packet.data() + sizeof(std::uint32_t));
      if (magic != packet_magic) {
        return false;
      }

      wire_packet_header_t pkt_hdr {};
      std::memcpy(&pkt_hdr, packet.data() + sizeof(wire_input_header_t), sizeof(pkt_hdr));
      const auto flags = load_le<std::uint16_t>(packet.data() + sizeof(wire_input_header_t) + 2);
      if (pkt_hdr.version != protocol_version ||
          pkt_hdr.frame_count == 0 ||
          pkt_hdr.frame_count > max_frames_per_packet ||
          flags != 0) {
        return false;
      }

      if (out_frames) {
        out_frames->clear();
        out_frames->reserve(pkt_hdr.frame_count);
      }

      std::size_t offset = sizeof(wire_input_header_t) + sizeof(wire_packet_header_t);
      bool has_prev_seq = false;
      std::uint32_t prev_seq = 0;
      std::uint32_t batch_generation = 0;

      for (std::uint8_t f = 0; f < pkt_hdr.frame_count; ++f) {
        if (offset + sizeof(wire_frame_header_t) > packet.size()) {
          return false;
        }

        const auto *fh = packet.data() + offset;
        const auto kind_raw = fh[0];
        const auto contact_count = fh[1];
        const auto reserved = load_le<std::uint16_t>(fh + 2);
        const auto sequence = load_le<std::uint32_t>(fh + 4);
        const auto generation = load_le<std::uint32_t>(fh + 8);
        const auto timestamp_us = load_le<std::uint32_t>(fh + 12);
        offset += sizeof(wire_frame_header_t);

        if (reserved != 0 || sequence == 0) {
          return false;
        }

        if (kind_raw != static_cast<std::uint8_t>(frame_kind_e::move) &&
            kind_raw != static_cast<std::uint8_t>(frame_kind_e::transition) &&
            kind_raw != static_cast<std::uint8_t>(frame_kind_e::cancel_all)) {
          return false;
        }
        const auto kind = static_cast<frame_kind_e>(kind_raw);

        if (pkt_hdr.frame_count > 1 && kind != frame_kind_e::move) {
          return false;
        }
        if (has_prev_seq) {
          if (!is_sequence_newer(sequence, prev_seq) || generation != batch_generation) {
            return false;
          }
        }
        has_prev_seq = true;
        prev_seq = sequence;
        batch_generation = generation;

        if (kind == frame_kind_e::cancel_all) {
          if (contact_count != 0) {
            return false;
          }
        } else if (contact_count == 0 || contact_count > max_contacts) {
          return false;
        }

        const std::size_t contacts_bytes = static_cast<std::size_t>(contact_count) * sizeof(wire_contact_t);
        if (offset + contacts_bytes > packet.size()) {
          return false;
        }

        decoded_frame_t frame;
        if (out_frames) {
          frame.kind = kind;
          frame.sequence = sequence;
          frame.generation = generation;
          frame.timestamp_us = timestamp_us;
          frame.contacts.reserve(contact_count);
        }

        std::uint32_t seen_ids[max_contacts] {};
        for (std::uint8_t c = 0; c < contact_count; ++c) {
          const auto *wc = packet.data() + offset;
          offset += sizeof(wire_contact_t);

          const auto pointer_id = load_le<std::uint32_t>(wc + 0);
          const auto state = wc[4];
          const auto c_reserved = wc[5];
          const auto rotation = load_le<std::uint16_t>(wc + 6);

          std::uint8_t primary_state = 0;
          if (c_reserved != 0 || !valid_primary_state(state, primary_state)) {
            return false;
          }
          if (kind == frame_kind_e::move &&
              primary_state != contact_state_move &&
              primary_state != contact_state_hover) {
            return false;
          }
          if (rotation != rotation_unknown && rotation >= 360) {
            return false;
          }

          for (std::uint8_t prev = 0; prev < c; ++prev) {
            if (seen_ids[prev] == pointer_id) {
              return false;
            }
          }
          seen_ids[c] = pointer_id;

          float x = 0.0f;
          float y = 0.0f;
          float pressure = 0.0f;
          float major = 0.0f;
          float minor = 0.0f;
          if (!valid_unit_float(wc + 8, x) ||
              !valid_unit_float(wc + 12, y) ||
              !valid_unit_float(wc + 16, pressure) ||
              !valid_unit_float(wc + 20, major) ||
              !valid_unit_float(wc + 24, minor)) {
            return false;
          }

          if (out_frames) {
            frame.contacts.push_back(decoded_contact_t {
              pointer_id,
              state,
              rotation,
              x,
              y,
              pressure,
              major,
              minor,
            });
          }
        }

        if (out_frames) {
          out_frames->push_back(std::move(frame));
        }
      }

      return offset == packet.size();
    }

  }  // namespace

  bool is_sequence_newer(std::uint32_t candidate, std::uint32_t reference) {
    return candidate != reference && static_cast<std::int32_t>(candidate - reference) > 0;
  }

  bool validate_packet(std::span<const std::uint8_t> packet, std::uint32_t declared_size) {
    if (packet.size() < sizeof(wire_input_header_t)) {
      return false;
    }
    if (declared_size != packet.size() - sizeof(std::uint32_t)) {
      return false;
    }
    return decode_and_validate_impl(packet, nullptr);
  }

  bool is_move_only_packet(std::span<const std::uint8_t> packet) {
    if (packet.size() < sizeof(wire_input_header_t) + sizeof(wire_packet_header_t) + sizeof(wire_frame_header_t)) {
      return false;
    }
    const auto magic = load_le<std::uint32_t>(packet.data() + sizeof(std::uint32_t));
    if (magic != packet_magic) {
      return false;
    }
    const auto first_kind = packet[sizeof(wire_input_header_t) + sizeof(wire_packet_header_t)];
    return first_kind == static_cast<std::uint8_t>(frame_kind_e::move);
  }

  bool decode_packet(std::span<const std::uint8_t> packet, std::vector<decoded_frame_t> &out_frames) {
    if (!decode_and_validate_impl(packet, &out_frames)) {
      out_frames.clear();
      return false;
    }
    return true;
  }

  void session_state_t::reset() {
    has_sequence_ = false;
    last_sequence_ = 0;
    generation_initialized_ = false;
    current_generation_ = 0;
    active_contacts_.clear();
  }

  std::vector<decoded_frame_t> session_state_t::accept_packet(std::span<const std::uint8_t> packet) {
    std::vector<decoded_frame_t> decoded;
    if (!decode_packet(packet, decoded)) {
      return {};
    }

    std::vector<decoded_frame_t> accepted;
    accepted.reserve(decoded.size());

    for (auto &frame : decoded) {
      if (has_sequence_ && !is_sequence_newer(frame.sequence, last_sequence_)) {
        continue;
      }
      has_sequence_ = true;
      last_sequence_ = frame.sequence;

      if (frame.kind == frame_kind_e::cancel_all) {
        generation_initialized_ = true;
        current_generation_ = frame.generation;
        active_contacts_.clear();
        accepted.push_back(std::move(frame));
        continue;
      }

      if (frame.kind == frame_kind_e::move) {
        if (!generation_initialized_ || frame.generation != current_generation_ || active_contacts_.empty()) {
          continue;
        }
        std::erase_if(frame.contacts, [this](const decoded_contact_t &contact) {
          return !active_contacts_.contains(contact.pointer_id);
        });
        if (frame.contacts.empty()) {
          continue;
        }
        accepted.push_back(std::move(frame));
        continue;
      }

      // TRANSITION frame: synchronize generation and filter invalid orphan moves/releases safely.
      generation_initialized_ = true;
      current_generation_ = frame.generation;

      std::vector<decoded_contact_t> applied_contacts;
      applied_contacts.reserve(frame.contacts.size());
      for (const auto &contact : frame.contacts) {
        const auto primary = static_cast<std::uint8_t>(contact.state & contact_state_mask);
        if (primary == contact_state_down) {
          active_contacts_[contact.pointer_id] = true;
          applied_contacts.push_back(contact);
        } else if (primary == contact_state_hover) {
          active_contacts_[contact.pointer_id] = false;
          applied_contacts.push_back(contact);
        } else if (primary == contact_state_move) {
          if (active_contacts_.contains(contact.pointer_id)) {
            applied_contacts.push_back(contact);
          }
        } else if (primary == contact_state_up ||
                   primary == contact_state_cancel ||
                   primary == contact_state_hover_leave) {
          if (active_contacts_.contains(contact.pointer_id)) {
            applied_contacts.push_back(contact);
            active_contacts_.erase(contact.pointer_id);
          }
        }
      }

      if (!applied_contacts.empty()) {
        frame.contacts = std::move(applied_contacts);
        accepted.push_back(std::move(frame));
      }
    }

    return accepted;
  }

}  // namespace velvet_multitouch
