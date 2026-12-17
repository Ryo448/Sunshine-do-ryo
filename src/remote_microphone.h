/**
 * @file src/remote_microphone.h
 * @brief Client microphone control-stream protocol (legacy 0x5510 and WebRTC 0x5512/0x5513) and
 *        Windows WASAPI virtual microphone playback receiver.
 */

#ifndef SRC_REMOTE_MICROPHONE_H_
#define SRC_REMOTE_MICROPHONE_H_

// standard includes
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>

// local includes
#include "webrtc_mic_protocol.h"

namespace remote_microphone {
  /**
   * @brief The control-stream message type a legacy microphone frame arrives as.
   */
  inline constexpr std::uint16_t packet_type = 0x5510;

  /**
   * @brief The bit this host sets in `x-ss-general.featureFlags` for legacy microphone support.
   */
  inline constexpr std::uint32_t host_feature = 0x100;

  /**
   * @brief The bit a client sets in `x-ml-general.featureFlags` for legacy microphone support.
   */
  inline constexpr std::uint32_t client_feature = 0x04;

  /**
   * @brief Samples in one 20 ms 48 kHz mono frame.
   */
  inline constexpr int frame_samples = 960;

  /**
   * @brief The largest Opus payload a legacy frame may carry.
   */
  inline constexpr std::size_t max_opus_bytes = 1500;

  /**
   * @brief The size of the legacy frame header, before the encoded bytes.
   */
  inline constexpr std::size_t header_bytes = 8;

  /**
   * @brief One legacy client microphone frame, with the encoded bytes pointed at rather than copied.
   */
  struct frame_t {
    std::uint16_t sequence;  ///< Increments by one per frame and wraps at 65535.
    std::uint32_t timestamp;  ///< Samples since the first frame of the session.
    std::span<const unsigned char> opus;  ///< The encoded frame.
  };

  /**
   * @brief Split a legacy control-stream payload into a microphone frame, copying and decoding nothing.
   *
   * @param bytes The payload that arrived, with the message type already taken off.
   * @param frame Set to the frame's fields when, and only when, the call returns `true`.
   * @return `true` when the payload is a whole frame whose stated payload length matches the bytes that arrived.
   */
  inline bool parse(std::span<const unsigned char> bytes, frame_t &frame) noexcept {
    if (bytes.size() < header_bytes + 1 || bytes.size() > header_bytes + max_opus_bytes) {
      return false;
    }

    const auto opus_bytes = (std::uint16_t(bytes[2]) << 8) | bytes[3];
    if (opus_bytes == 0 || std::size_t(opus_bytes) + header_bytes != bytes.size()) {
      return false;
    }

    frame.sequence = (std::uint16_t(bytes[0]) << 8) | bytes[1];
    frame.timestamp = (std::uint32_t(bytes[4]) << 24) | (std::uint32_t(bytes[5]) << 16) |
                      (std::uint32_t(bytes[6]) << 8) | bytes[7];
    frame.opus = bytes.subspan(header_bytes);

    return true;
  }

  /**
   * @brief Decide whether one frame number follows another across the 16-bit wrap.
   *
   * @param incoming The number on the frame that just arrived.
   * @param previous The number on the last frame that was accepted.
   * @return `true` when `incoming` is ahead of `previous`.
   */
  inline bool newer(std::uint16_t incoming, std::uint16_t previous) noexcept {
    const auto ahead = std::uint16_t(incoming - previous);

    return ahead != 0 && ahead < 0x8000;
  }

  /**
   * @brief Decide whether a client is allowed to send legacy 0x5510 microphone frames.
   *
   * @param client_features The `x-ml-general.featureFlags` the client negotiated with.
   * @param control_protocol_type The control protocol variant the session settled on.
   * @param decrypted `true` when the payload was taken out of an encrypted control message.
   * @return `true` when the frame may be routed to the receiver.
   */
  inline bool allowed(std::uint32_t client_features, int control_protocol_type, bool decrypted) noexcept {
    return (client_features & client_feature) != 0 && control_protocol_type == 13 && decrypted;
  }

#ifdef _WIN32
  /**
   * @brief Check whether the configured playback endpoint is available for microphone forwarding.
   * @param device Exact Windows endpoint name or ID.
   * @return True when a matching playback endpoint is active.
   */
  bool available(const std::string &device);

  /**
   * @brief Decode one peer's legacy 0x5510 microphone and feed the configured playback endpoint on a worker.
   */
  class receiver_t {
  public:
    /**
     * @brief Create a legacy receiver for an endpoint.
     * @param device Exact Windows endpoint name or ID.
     */
    explicit receiver_t(const std::string &device);
    ~receiver_t();

    /**
     * @brief Submit one validated frame from the peer's control stream.
     * @param frame Frame whose Opus bytes are valid for this call.
     */
    void submit(const frame_t &frame);

  private:
    struct impl_t;  ///< Decoder, bounded queue, and WASAPI worker state.
    std::unique_ptr<impl_t> state;  ///< Receiver implementation.
  };

  /**
   * @brief Receive one peer's WebRTC + Opus microphone track via libwebrtc/NetEq and render to WASAPI.
   */
  class webrtc_receiver_t {
  public:
    /**
     * @brief Callback invoked to enqueue an encrypted `0x5513` JSON signaling reply to the client.
     */
    using signal_sender_t = std::function<void(std::string)>;

    /**
     * @brief Construct a WebRTC microphone receiver targeting a Windows playback endpoint.
     * @param device Exact Windows endpoint name or ID.
     * @param signal_sender Thread-safe callback used to send signaling JSON back to the client.
     */
    webrtc_receiver_t(const std::string &device, signal_sender_t signal_sender);
    ~webrtc_receiver_t();

    webrtc_receiver_t(const webrtc_receiver_t &) = delete;
    webrtc_receiver_t &operator=(const webrtc_receiver_t &) = delete;

    /**
     * @brief Process a validated client-to-host signaling message (`0x5512`).
     * @param signal Parsed signaling message.
     */
    void handle_signal(const webrtc_mic::client_signal_t &signal);

    /**
     * @brief Stop WebRTC reception and release any held audio endpoint immediately.
     */
    void stop();

    /**
     * @brief Return whether a WebRTC microphone session is currently active or negotiating.
     * @return True when an active session ID is bound.
     */
    bool active() const noexcept;

  private:
    struct impl_t;  ///< NetEq session, signaling worker, and native-mix-format WASAPI worker.
    std::unique_ptr<impl_t> state;  ///< Receiver implementation.
  };
#else
  /**
   * @brief Report remote microphone availability on platforms without a playback backend.
   * @return False.
   */
  inline bool available(const std::string &) {
    return false;
  }
#endif
}  // namespace remote_microphone

#endif  // SRC_REMOTE_MICROPHONE_H_
