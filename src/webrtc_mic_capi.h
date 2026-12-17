/**
 * @file src/webrtc_mic_capi.h
 * @brief Pure C ABI for the official libwebrtc + NetEq microphone receiver DLL.
 *
 * `sunshine.exe` (built with MinGW-w64 UCRT64) loads `sunshine_webrtc_mic.dll` (built with MSVC `/MT`
 * against prebuilt Google `libwebrtc`) dynamically via `LoadLibraryW` so C++ ABI differences never cross
 * the boundary.
 */

#ifndef SRC_WEBRTC_MIC_CAPI_H_
#define SRC_WEBRTC_MIC_CAPI_H_

// standard includes
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Binary ABI version exported by `sunshine_webrtc_mic.dll`.
 */
#define SWM_ABI_VERSION 1

/**
 * @brief Fixed audio parameters produced by NetEq pull calls (48 kHz mono, 10 ms = 480 samples).
 */
#define SWM_SAMPLE_RATE 48000
#define SWM_CHANNELS 1
#define SWM_FRAME_SAMPLES_10MS 480

#if defined(_WIN32)
  #if defined(SWM_BUILD_DLL)
    #define SWM_API __declspec(dllexport)
  #else
    #define SWM_API
  #endif
#else
  #define SWM_API
#endif

/**
 * @brief Opaque WebRTC receive-only microphone session handle.
 */
typedef struct swm_session_t swm_session_t;

/**
 * @brief Session creation options.
 */
typedef struct swm_config_t {
  uint32_t struct_size;  ///< Must be `sizeof(swm_config_t)`.
  int32_t jitter_buffer_min_delay_ms;  ///< Optional minimum NetEq delay hint in ms (0 for default).
  int32_t enable_opus_fec;  ///< Non-zero to require/advertise `useinbandfec=1` in SDP answer.
} swm_config_t;

/**
 * @brief Asynchronous signaling and state callbacks invoked by the WebRTC signaling/network threads.
 */
typedef struct swm_callbacks_t {
  uint32_t struct_size;  ///< Must be `sizeof(swm_callbacks_t)`.
  void (*on_local_answer)(void *user_ctx, const char *sdp);  ///< Called with the generated SDP answer string.
  void (*on_ice_candidate)(void *user_ctx, const char *mid, int mline, const char *candidate);  ///< Called per gathered local ICE candidate.
  void (*on_state_change)(void *user_ctx, const char *state, const char *reason);  ///< Called when ICE/connection state changes.
} swm_callbacks_t;

/**
 * @brief Return the compiled ABI version of the DLL.
 * @return `SWM_ABI_VERSION`.
 */
SWM_API int swm_abi_version(void);

/**
 * @brief Create a receive-only WebRTC microphone session backed by Google libwebrtc + NetEq.
 *
 * @param cfg Optional configuration (may be `NULL` for defaults).
 * @param cbs Callback table (must be non-null with valid `struct_size`).
 * @param user_ctx Opaque pointer forwarded to all callbacks.
 * @return New session handle, or `NULL` on failure.
 */
SWM_API swm_session_t *swm_session_create(const swm_config_t *cfg, const swm_callbacks_t *cbs, void *user_ctx);

/**
 * @brief Close the PeerConnection, stop WebRTC threads, and free all session resources.
 *
 * Safe to call with `NULL`. Blocks until all internal callbacks have stopped firing.
 *
 * @param session Session handle returned by `swm_session_create()`.
 */
SWM_API void swm_session_destroy(swm_session_t *session);

/**
 * @brief Apply a remote SDP offer, configure a `recvonly` Opus track, and emit a local SDP answer.
 *
 * @param session Valid session handle.
 * @param offer_sdp Null-terminated SDP offer string.
 * @return 0 on success, non-zero on parse/negotiation error.
 */
SWM_API int swm_session_set_remote_offer(swm_session_t *session, const char *offer_sdp);

/**
 * @brief Add a remote Trickle ICE candidate.
 *
 * @param session Valid session handle.
 * @param mid Media ID (`sdpMid`).
 * @param mline Media line index (`sdpMLineIndex`).
 * @param candidate Candidate attribute line (`candidate:...`).
 * @return 0 on success, non-zero on error.
 */
SWM_API int swm_session_add_ice_candidate(swm_session_t *session, const char *mid, int mline, const char *candidate);

/**
 * @brief Pull exactly 10 ms (480 samples) of mono 48 kHz int16 PCM from NetEq.
 *
 * If WebRTC playout has not started yet, fills `out_pcm` with zeros and sets `*out_has_audio = 0`.
 *
 * @param session Valid session handle.
 * @param out_pcm Destination buffer with capacity for at least `SWM_FRAME_SAMPLES_10MS` samples.
 * @param max_samples Capacity of `out_pcm` in samples.
 * @param out_samples Optional output receiving the number of samples written (480 on success).
 * @param out_has_audio Optional output set to 1 when playout is active and audio is non-silent, else 0.
 * @return 0 on success, non-zero on invalid arguments.
 */
SWM_API int swm_session_pull_pcm_10ms(
  swm_session_t *session,
  int16_t *out_pcm,
  size_t max_samples,
  int *out_samples,
  int *out_has_audio
);

/**
 * @brief Query live PeerConnection + NetEq statistics as a JSON object string.
 *
 * @param session Valid session handle.
 * @param out_buf Destination buffer for null-terminated UTF-8 JSON.
 * @param out_cap Capacity of `out_buf` in bytes.
 * @return Number of bytes written (excluding null terminator) on success, or negative on error.
 */
SWM_API int swm_session_get_stats_json(swm_session_t *session, char *out_buf, size_t out_cap);

#ifdef __cplusplus
}
#endif

#endif  // SRC_WEBRTC_MIC_CAPI_H_
