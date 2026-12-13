/**
 * @file globals.h
 * @brief Declarations for globally accessible variables and functions.
 */
#pragma once

// standard includes
#include <atomic>

// local includes
#include "entry_handler.h"
#include "thread_pool.h"

/**
 * @brief A boolean flag to indicate whether the cursor should be displayed.
 */
extern std::atomic<bool> display_cursor;  // NOSONAR(cpp:S5421): Input shortcuts update this flag while capture threads read it.

/**
 * @brief Effective cursor visibility flag observed by capture backends (false while local cursor mode suppresses video cursor compositing).
 */
extern std::atomic<bool> capture_cursor;  // NOSONAR(cpp:S5421): Stream control and input shortcuts update this flag while capture threads read it.

/**
 * @brief Recompute `capture_cursor` from `display_cursor` and active local cursor suppressions.
 */
void sync_capture_cursor();

/**
 * @brief Suppress host cursor compositing in captured video frames for an active local cursor session.
 */
void increment_local_cursor_suppression();

/**
 * @brief Release a video cursor compositing suppression when local cursor mode is disabled or a session ends.
 */
void decrement_local_cursor_suppression();

/**
 * @brief Return the number of active sessions currently suppressing video cursor compositing.
 *
 * @return Active local cursor suppression count.
 */
int local_cursor_suppression_count();

/**
 * @brief A thread pool for processing tasks.
 */
extern thread_pool_util::ThreadPool task_pool;

#ifdef _WIN32
  // Declare global singleton used for NVIDIA control panel modifications
  #include "platform/windows/nvprefs/nvprefs_interface.h"

/**
 * @brief A global singleton used for NVIDIA control panel modifications.
 */
extern nvprefs::nvprefs_interface nvprefs_instance;
#endif

/**
 * @brief Handles process-wide communication.
 */
namespace mail {
/**
 * @def MAIL(x)
 * @brief Macro for MAIL.
 */
#define MAIL(x) \
  constexpr auto x = std::string_view { \
    #x \
  }

  /**
   * @brief A process-wide communication mechanism.
   */
  extern safe::mail_t man;

  // Global mail
  MAIL(shutdown);  ///< Shutdown.
  MAIL(broadcast_shutdown);  ///< Broadcast shutdown.
  MAIL(video_packets);  ///< Video packets.
  MAIL(audio_packets);  ///< Audio packets.
  MAIL(switch_display);  ///< Switch display.

  // Local mail
  MAIL(touch_port);  ///< Touch port.
  MAIL(idr);  ///< IDR.
  MAIL(invalidate_ref_frames);  ///< Invalidate ref frames.
  MAIL(gamepad_feedback);  ///< Gamepad feedback.
  MAIL(hdr);  ///< HDR.
#undef MAIL

}  // namespace mail
