/**
 * @file src/velvet_cursor.h
 * @brief Host-side cursor suppression and shape capture service for the Velvet Local Cursor Protocol.
 */

#ifndef SRC_VELVET_CURSOR_H_
#define SRC_VELVET_CURSOR_H_

// standard includes
#include <chrono>
#include <cstdint>
#include <memory>

// local includes
#include "velvet_cursor_protocol.h"

namespace velvet_cursor {

  /**
   * @brief Restore host cursor visibility on process startup in case a previous Duo Sunshine process
   *        was terminated abruptly while local cursor mode was active.
   */
  void restore_host_cursor_on_startup();

  /**
   * @brief Increment the count of sessions with Velvet local cursor mode active.
   *
   * On Windows/Duo, this starts the desktop-synced cursor monitor worker and suppresses the host
   * system cursor in the DuoIdd video stream via the Windows Magnification API while continuing to
   * capture cursor shape/visibility updates for `0x5560`.
   */
  void acquire_local_cursor();

  /**
   * @brief Decrement the count of sessions with Velvet local cursor mode active.
   *
   * When the last active session releases local cursor mode, host video cursor compositing is
   * immediately restored and the monitor worker stops cleanly.
   */
  void release_local_cursor();

  /**
   * @brief Wake the cursor monitor immediately so the latest cursor shape/visibility is captured now.
   */
  void request_immediate_capture();

  /**
   * @brief Wait briefly for a freshly captured cursor snapshot after `0x5561` enable.
   *
   * @param min_sequence Minimum snapshot generation greater than or equal to the caller's target.
   * @param timeout Maximum wait time.
   * @param out_sequence Receives the sequence number of the returned snapshot when non-null.
   * @return Shared pointer to the latest captured cursor snapshot, or nullptr if unavailable.
   */
  std::shared_ptr<const cursor_image_t> wait_for_snapshot(
    std::uint64_t min_sequence,
    std::chrono::milliseconds timeout,
    std::uint64_t *out_sequence = nullptr
  );

  /**
   * @brief Return the monotonic generation counter of the latest published cursor snapshot.
   */
  std::uint64_t current_sequence() noexcept;

  /**
   * @brief Return the latest published cursor snapshot (or nullptr if none has been captured yet).
   */
  std::shared_ptr<const cursor_image_t> latest_snapshot();

  /**
   * @brief Stop the cursor monitor worker and guarantee host cursor visibility is restored on shutdown.
   */
  void shutdown();

}  // namespace velvet_cursor

#endif  // SRC_VELVET_CURSOR_H_
