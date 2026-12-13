/**
 * @file globals.cpp
 * @brief Definitions for globally accessible variables and functions.
 */
// local includes
#include "globals.h"

safe::mail_t mail::man;
thread_pool_util::ThreadPool task_pool;
std::atomic<bool> display_cursor {true};  // NOSONAR(cpp:S6012): GCC 15 rejects CTAD after the explicit extern declaration.
std::atomic<bool> capture_cursor {true};  // NOSONAR(cpp:S6012): GCC 15 rejects CTAD after the explicit extern declaration.

namespace {
  std::atomic<int> local_cursor_suppression_sessions {0};  // NOSONAR(cpp:S6012): GCC 15 rejects CTAD on atomic initialization.
}  // namespace

void sync_capture_cursor() {
  const bool suppressed = local_cursor_suppression_sessions.load(std::memory_order_acquire) > 0;
  capture_cursor.store(!suppressed && display_cursor.load(std::memory_order_acquire), std::memory_order_release);
}

void increment_local_cursor_suppression() {
  local_cursor_suppression_sessions.fetch_add(1, std::memory_order_acq_rel);
  sync_capture_cursor();
}

void decrement_local_cursor_suppression() {
  int current = local_cursor_suppression_sessions.load(std::memory_order_acquire);
  while (current > 0 && !local_cursor_suppression_sessions.compare_exchange_weak(current, current - 1, std::memory_order_acq_rel)) {
    // Retry until decremented or already zero.
  }
  sync_capture_cursor();
}

int local_cursor_suppression_count() {
  return local_cursor_suppression_sessions.load(std::memory_order_acquire);
}

#ifdef _WIN32
nvprefs::nvprefs_interface nvprefs_instance;
#endif
