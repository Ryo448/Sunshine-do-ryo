/**
 * @file src/webrtc_mic_protocol.h
 * @brief Authenticated signaling protocol for the WebRTC + Opus microphone track.
 *
 * SDP offers/answers, Trickle ICE candidates, mute/gain updates, and diagnostics travel as JSON payloads
 * inside AES-GCM encrypted GameStream control packets (`0x5512` client -> host, `0x5513` host -> client).
 */

#ifndef SRC_WEBRTC_MIC_PROTOCOL_H_
#define SRC_WEBRTC_MIC_PROTOCOL_H_

// standard includes
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

// lib includes
#include <nlohmann/json.hpp>

namespace webrtc_mic {
  /**
   * @brief Feature bit in `x-ss-general.featureFlags` advertising WebRTC Opus microphone support.
   */
  inline constexpr std::uint32_t host_feature = 0x00100000u;

  /**
   * @brief Feature bit in `x-ml-general.featureFlags` advertising client WebRTC microphone support.
   */
  inline constexpr std::uint32_t client_feature = 0x00100000u;

  /**
   * @brief Control-stream packet type for client-to-host WebRTC microphone signaling JSON.
   */
  inline constexpr std::uint16_t packet_type_client_signal = 0x5512u;

  /**
   * @brief Control-stream packet type for host-to-client WebRTC microphone signaling JSON.
   */
  inline constexpr std::uint16_t packet_type_host_signal = 0x5513u;

  /**
   * @brief Protocol schema version carried in the `"v"` field.
   */
  inline constexpr int protocol_version = 1;

  /**
   * @brief Maximum permitted UTF-8 JSON signaling payload size in bytes.
   */
  inline constexpr std::size_t max_signal_bytes = 32768u;

  /**
   * @brief Minimum and maximum client-requested host microphone gain percentage.
   */
  inline constexpr int min_gain_percent = 0;
  inline constexpr int max_gain_percent = 300;
  inline constexpr int default_gain_percent = 100;

  /**
   * @brief Recognized client-to-host signaling message types.
   */
  enum class client_signal_type_e {
    offer,  ///< SDP offer initiating or renegotiating the sendonly->recvonly audio track.
    candidate,  ///< Trickle ICE candidate.
    mute,  ///< Immediate mute/unmute state notification.
    gain,  ///< Host post-NetEq gain update (0..300%).
    stop,  ///< Explicit teardown request when client stops microphone capture.
    stats_req,  ///< Diagnostics snapshot request.
  };

  /**
   * @brief Validated client-to-host signaling message.
   */
  struct client_signal_t {
    client_signal_type_e type = client_signal_type_e::stop;  ///< Parsed message type.
    std::uint32_t sid = 0;  ///< Monotonic client-side mic generation ID.
    std::string sdp;  ///< SDP offer string (populated for `offer`).
    std::string mid;  ///< Candidate `sdpMid` (populated for `candidate`).
    int mline = 0;  ///< Candidate `sdpMLineIndex` (populated for `candidate`).
    std::string candidate;  ///< Candidate `a=candidate:...` string (populated for `candidate`).
    bool muted = false;  ///< Mute flag (populated for `mute` and optionally `offer`).
    int gain = default_gain_percent;  ///< Gain percentage 0..300 (populated for `gain` and optionally `offer`).
  };

  /**
   * @brief Check whether a session is authorized to exchange WebRTC microphone signaling.
   *
   * Requires the client to have advertised `client_feature`, the session to use the encrypted ENet
   * control protocol (`controlProtocolType == 13`), and the payload to have emerged from decryption.
   *
   * @param client_features Client `x-ml-general.featureFlags` bitmask.
   * @param control_protocol_type Negotiated control protocol type.
   * @param decrypted True when the packet arrived inside an encrypted control envelope.
   * @return True if signaling is permitted for this session.
   */
  inline bool allowed(std::uint32_t client_features, int control_protocol_type, bool decrypted) noexcept {
    return (client_features & client_feature) != 0u && control_protocol_type == 13 && decrypted;
  }

  /**
   * @brief Parse and validate a client-to-host WebRTC signaling JSON payload.
   *
   * @param payload Raw UTF-8 JSON bytes from control packet `0x5512`.
   * @param out Parsed message written on success.
   * @return True when JSON is well-formed, bounded, versioned, and passes type-specific checks.
   */
  inline bool parse_client_signal(std::string_view payload, client_signal_t &out) {
    if (payload.empty() || payload.size() > max_signal_bytes) {
      return false;
    }

    const auto doc = nlohmann::json::parse(payload.begin(), payload.end(), nullptr, false);
    if (doc.is_discarded() || !doc.is_object()) {
      return false;
    }

    if (!doc.contains("v") || !doc["v"].is_number_integer() || doc["v"].get<int>() != protocol_version) {
      return false;
    }
    if (!doc.contains("sid") || !doc["sid"].is_number_unsigned() || doc["sid"].get<std::uint64_t>() == 0 ||
        doc["sid"].get<std::uint64_t>() > 0xFFFFFFFFULL) {
      return false;
    }
    if (!doc.contains("type") || !doc["type"].is_string()) {
      return false;
    }

    client_signal_t parsed {};
    parsed.sid = doc["sid"].get<std::uint32_t>();
    const auto type_str = doc["type"].get<std::string>();

    if (type_str == "offer") {
      if (!doc.contains("sdp") || !doc["sdp"].is_string()) {
        return false;
      }
      parsed.type = client_signal_type_e::offer;
      parsed.sdp = doc["sdp"].get<std::string>();
      if (parsed.sdp.empty()) {
        return false;
      }
      if (doc.contains("muted")) {
        if (!doc["muted"].is_boolean()) {
          return false;
        }
        parsed.muted = doc["muted"].get<bool>();
      }
      if (doc.contains("gain")) {
        if (!doc["gain"].is_number_integer()) {
          return false;
        }
        const int g = doc["gain"].get<int>();
        if (g < min_gain_percent || g > max_gain_percent) {
          return false;
        }
        parsed.gain = g;
      }
      out = std::move(parsed);
      return true;
    }

    if (type_str == "candidate") {
      if (!doc.contains("candidate") || !doc["candidate"].is_string() ||
          !doc.contains("mline") || !doc["mline"].is_number_integer()) {
        return false;
      }
      parsed.type = client_signal_type_e::candidate;
      parsed.candidate = doc["candidate"].get<std::string>();
      parsed.mline = doc["mline"].get<int>();
      if (parsed.candidate.empty() || parsed.mline < 0) {
        return false;
      }
      if (doc.contains("mid")) {
        if (!doc["mid"].is_string()) {
          return false;
        }
        parsed.mid = doc["mid"].get<std::string>();
      }
      out = std::move(parsed);
      return true;
    }

    if (type_str == "mute") {
      if (!doc.contains("muted") || !doc["muted"].is_boolean()) {
        return false;
      }
      parsed.type = client_signal_type_e::mute;
      parsed.muted = doc["muted"].get<bool>();
      out = std::move(parsed);
      return true;
    }

    if (type_str == "gain") {
      if (!doc.contains("gain") || !doc["gain"].is_number_integer()) {
        return false;
      }
      const int g = doc["gain"].get<int>();
      if (g < min_gain_percent || g > max_gain_percent) {
        return false;
      }
      parsed.type = client_signal_type_e::gain;
      parsed.gain = g;
      out = std::move(parsed);
      return true;
    }

    if (type_str == "stop") {
      parsed.type = client_signal_type_e::stop;
      out = std::move(parsed);
      return true;
    }

    if (type_str == "stats_req") {
      parsed.type = client_signal_type_e::stats_req;
      out = std::move(parsed);
      return true;
    }

    return false;
  }

  /**
   * @brief Serialize a host-to-client SDP answer JSON message.
   *
   * @param sid Client session generation ID.
   * @param sdp Local SDP answer string.
   * @return Serialized JSON string, or empty string if it exceeds `max_signal_bytes`.
   */
  inline std::string serialize_answer(std::uint32_t sid, std::string_view sdp) {
    nlohmann::json j = {
      {"v", protocol_version},
      {"sid", sid},
      {"type", "answer"},
      {"sdp", sdp},
    };
    auto out = j.dump();
    return out.size() <= max_signal_bytes ? out : std::string {};
  }

  /**
   * @brief Serialize a host-to-client Trickle ICE candidate JSON message.
   *
   * @param sid Client session generation ID.
   * @param mid Media ID (`sdpMid`).
   * @param mline Media line index (`sdpMLineIndex`).
   * @param candidate ICE candidate string.
   * @return Serialized JSON string, or empty string if it exceeds `max_signal_bytes`.
   */
  inline std::string serialize_candidate(std::uint32_t sid, std::string_view mid, int mline, std::string_view candidate) {
    nlohmann::json j = {
      {"v", protocol_version},
      {"sid", sid},
      {"type", "candidate"},
      {"mid", mid},
      {"mline", mline},
      {"candidate", candidate},
    };
    auto out = j.dump();
    return out.size() <= max_signal_bytes ? out : std::string {};
  }

  /**
   * @brief Serialize a host-to-client state notification JSON message.
   *
   * @param sid Client session generation ID.
   * @param state State name (e.g. `"connected"`, `"failed"`, `"stopped"`).
   * @param reason Optional context or failure reason.
   * @return Serialized JSON string, or empty string if it exceeds `max_signal_bytes`.
   */
  inline std::string serialize_state(std::uint32_t sid, std::string_view state, std::string_view reason = {}) {
    nlohmann::json j = {
      {"v", protocol_version},
      {"sid", sid},
      {"type", "state"},
      {"state", state},
      {"reason", reason},
    };
    auto out = j.dump();
    return out.size() <= max_signal_bytes ? out : std::string {};
  }

  /**
   * @brief Serialize a host-to-client diagnostics stats JSON message.
   *
   * @param sid Client session generation ID.
   * @param stats_obj JSON object containing host NetEq and output sink metrics.
   * @return Serialized JSON string, or empty string if it exceeds `max_signal_bytes`.
   */
  inline std::string serialize_stats(std::uint32_t sid, const nlohmann::json &stats_obj) {
    nlohmann::json j = {
      {"v", protocol_version},
      {"sid", sid},
      {"type", "stats"},
      {"stats", stats_obj},
    };
    auto out = j.dump();
    return out.size() <= max_signal_bytes ? out : std::string {};
  }
}  // namespace webrtc_mic

#endif  // SRC_WEBRTC_MIC_PROTOCOL_H_
