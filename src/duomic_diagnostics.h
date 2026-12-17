/**
 * @file src/duomic_diagnostics.h
 * @brief Aggregate microphone delivery counters for the temporary diagnostic build.
 */
#pragma once

// standard includes
#include <algorithm>
#include <cstdint>
#include <optional>

// local includes
#include "duomic_protocol.h"

namespace duomic {
  /**
   * @brief One diagnostic window, containing counters and sequence identifiers.
   */
  struct diagnostic_window_t {
    std::uint64_t duration_ms {};  ///< Time covered by this report.
    std::uint64_t max_arrival_gap_ms {};  ///< Largest gap seen between arrivals.
    std::uint64_t arrival_age_ms {};  ///< Time since the most recent arrival.
    std::uint64_t received {};  ///< Packets handed to the microphone receiver.
    std::uint64_t missing_in_jumps {};  ///< Sequence numbers skipped when a newer packet arrived.
    std::uint64_t bridge_unavailable {};  ///< Packets with no live bridge.
    std::uint64_t malformed {};  ///< Packets whose header did not parse.
    std::uint64_t stale {};  ///< Duplicated or old packets.
    std::uint64_t rate_limited {};  ///< Packets refused by the rate limit.
    std::uint64_t writer_busy {};  ///< Packets refused because another stream owns the bridge.
    std::uint64_t decode_errors {};  ///< Packets which did not decode to the expected sample count.
    std::uint64_t written {};  ///< Frames committed to the shared bridge.
    int first_sequence {-1};  ///< First parseable client sequence, or -1 when no packet parsed.
    int last_sequence {-1};  ///< Last parseable client sequence, including out-of-order packets.
    std::uint32_t bridge_sequence {};  ///< Last slot committed by this writer during the stream.
  };

  /**
   * @brief Collect a rolling microphone report on the control thread.
   */
  class microphone_diagnostics_t {
  public:
    diagnostic_window_t counters;  ///< Current window's disposition counters and observed sequences.

    /**
     * @brief Record an arrival before any bridge or protocol checks.
     * @param now Monotonic wall-clock tick in milliseconds.
     */
    void on_arrival(std::uint64_t now) {
      if (!started) {
        started = now;
      }
      if (previous_arrival) {
        counters.max_arrival_gap_ms = (std::max) (counters.max_arrival_gap_ms, now - *previous_arrival);
      }
      previous_arrival = now;
      ++counters.received;
    }

    /**
     * @brief Observe a parsed sequence while retaining the highest sequence across report boundaries.
     * @param sequence The sender's wrapping frame number.
     */
    void on_sequence(std::uint16_t sequence) {
      if (counters.first_sequence == -1) {
        counters.first_sequence = sequence;
      }
      counters.last_sequence = sequence;
      if (!highest_sequence) {
        highest_sequence = sequence;
      } else if (newer(sequence, *highest_sequence)) {
        counters.missing_in_jumps += std::uint16_t(sequence - *highest_sequence) - 1;
        highest_sequence = sequence;
      }
    }

    /**
     * @brief Count a bridge write after it has been committed.
     * @param sequence The committed slot sequence visible to Duo.
     */
    void on_write(std::uint32_t sequence) {
      ++counters.written;
      last_bridge_sequence = sequence;
    }

    /**
     * @brief Finish a one-second report and clear only its counters.
     * @param now Monotonic wall-clock tick in milliseconds.
     * @param closing Whether to include the final partial window.
     * @return A completed window, including empty windows once audio has started.
     */
    std::optional<diagnostic_window_t> take(std::uint64_t now, bool closing = false) {
      if (!started || now == *started || (!closing && now - *started < 1000)) {
        return std::nullopt;
      }
      counters.duration_ms = now - *started;
      counters.arrival_age_ms = now - *previous_arrival;
      counters.bridge_sequence = last_bridge_sequence;
      auto result = counters;
      counters = {};
      started = now;
      return result;
    }

  private:
    std::optional<std::uint64_t> started;  ///< Start of the current window.
    std::optional<std::uint64_t> previous_arrival;  ///< Timestamp of the most recent packet.
    std::optional<std::uint16_t> highest_sequence;  ///< Most recent in-order packet sequence.
    std::uint32_t last_bridge_sequence {};  ///< Most recent slot committed to Duo.
  };
}  // namespace duomic
