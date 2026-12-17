/**
 * @file src/platform/windows/webrtc_mic_loader.h
 * @brief Dynamic loader for `sunshine_webrtc_mic.dll` across MinGW-w64 Sunshine binaries.
 */

#ifndef SRC_PLATFORM_WINDOWS_WEBRTC_MIC_LOADER_H_
#define SRC_PLATFORM_WINDOWS_WEBRTC_MIC_LOADER_H_

// standard includes
#include <cstddef>
#include <cstdint>
#include <string>

// local includes
#include "src/webrtc_mic_capi.h"

namespace webrtc_mic {
  /**
   * @brief Function pointer dispatch table resolved from `sunshine_webrtc_mic.dll`.
   */
  struct capi_table_t {
    decltype(&::swm_abi_version) abi_version = nullptr;  ///< Returns compiled DLL ABI version.
    decltype(&::swm_session_create) session_create = nullptr;  ///< Creates a WebRTC receive-only session.
    decltype(&::swm_session_destroy) session_destroy = nullptr;  ///< Destroys a WebRTC session.
    decltype(&::swm_session_set_remote_offer) set_remote_offer = nullptr;  ///< Applies remote SDP offer and emits answer.
    decltype(&::swm_session_add_ice_candidate) add_ice_candidate = nullptr;  ///< Adds remote ICE candidate.
    decltype(&::swm_session_pull_pcm_10ms) pull_pcm_10ms = nullptr;  ///< Pulls 10 ms mono 48 kHz PCM from NetEq.
    decltype(&::swm_session_get_stats_json) get_stats_json = nullptr;  ///< Queries live WebRTC/NetEq stats JSON.
  };

  /**
   * @brief Check whether `sunshine_webrtc_mic.dll` is loaded and matches `SWM_ABI_VERSION`.
   *
   * Safe to call repeatedly; loads the DLL at most once. Never throws or crashes if the DLL is absent.
   *
   * @return True when all required C-ABI symbols are available.
   */
  bool runtime_available();

  /**
   * @brief Return the resolved C-ABI function table, or `nullptr` if unavailable.
   *
   * @return Pointer to static dispatch table when loaded, else `nullptr`.
   */
  const capi_table_t *runtime_api();
}  // namespace webrtc_mic

#endif  // SRC_PLATFORM_WINDOWS_WEBRTC_MIC_LOADER_H_
