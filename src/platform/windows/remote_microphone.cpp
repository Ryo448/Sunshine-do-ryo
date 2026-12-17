/**
 * @file src/platform/windows/remote_microphone.cpp
 * @brief Route a client's microphone (WebRTC/NetEq or legacy 0x5510) into a native-format WASAPI playback endpoint.
 */
// standard includes
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

// platform includes
#include <audioclient.h>
#include <avrt.h>
#include <mmdeviceapi.h>
#include <windows.h>

// lib includes
#include <nlohmann/json.hpp>
#include <opus/opus.h>

// local includes
#include "src/logging.h"
#include "src/platform/windows/webrtc_mic_dsp.h"
#include "src/platform/windows/webrtc_mic_loader.h"
#include "src/remote_microphone.h"
#include "src/utility.h"
#include "utf_utils.h"

namespace remote_microphone {
  namespace {
    using namespace std::chrono_literals;
    using clock_t = std::chrono::steady_clock;
    using pcm_t = std::array<std::int16_t, frame_samples>;
    constexpr int sample_rate = 48000;  ///< Fixed sample rate of NetEq and the legacy microphone protocol.
    constexpr auto idle_timeout = 500ms;  ///< Silence before releasing the endpoint to another stream.
    constexpr auto frame_lifetime = 80ms;  ///< Maximum time a legacy decoded frame can wait to be played.
    constexpr std::size_t queue_capacity = 3;  ///< Keeps the legacy voice queue within 60 ms.
    constexpr REFERENCE_TIME shared_buffer_duration = 400000;  ///< 40 ms shared WASAPI buffer (in 100 ns units).
    constexpr PROPERTYKEY friendly_name {{0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 14};
    constexpr PROPERTYKEY iface_friendly_name {{0xb3f8fa53, 0x0004, 0x438e, {0x90, 0x03, 0x51, 0xa4, 0x6e, 0x13, 0x9b, 0xfc}}, 6};
    constexpr PROPERTYKEY iface_device_id {{0xb3f8fa53, 0x0004, 0x438e, {0x90, 0x03, 0x51, 0xa4, 0x6e, 0x13, 0x9b, 0xfc}}, 2};
    constexpr GUID kSubformatPcm {0x00000001, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
    constexpr GUID kSubformatIeeeFloat {0x00000003, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
    std::mutex playback_owner;  ///< One peer can feed the configured device at a time.

    /**
     * @brief Own a reference to a WASAPI or COM interface.
     * @param value Interface to release.
     */
    template<class T>
    void release(T *value) {
      value->Release();
    }

    template<class T>
    using com_ptr = util::safe_ptr<T, &release<T>>;
    using handle_t = util::safe_ptr_v2<void, BOOL, &CloseHandle>;

    /**
     * @brief Keep COM initialized while the thread holds audio interfaces.
     */
    struct com_scope_t {
      HRESULT result = CoInitializeEx(nullptr, COINIT_MULTITHREADED);  ///< Initialization status.

      ~com_scope_t() {
        if (SUCCEEDED(result)) {
          CoUninitialize();
        }
      }
    };

    /**
     * @brief Read a string property from an MMDevice property store.
     */
    std::wstring read_prop_string(IPropertyStore *store, const PROPERTYKEY &key) {
      if (!store) {
        return {};
      }
      PROPVARIANT value {};
      std::wstring out;
      if (SUCCEEDED(store->GetValue(key, &value)) && value.vt == VT_LPWSTR && value.pwszVal) {
        out = value.pwszVal;
      }
      PropVariantClear(&value);
      return out;
    }

    /**
     * @brief Strip Windows endpoint prefix `{N}.` from `PKEY_DeviceInterface_Id` so Render/Capture share the adapter ID.
     */
    std::wstring normalize_adapter_id(std::wstring raw) {
      if (raw.size() > 4 && raw[0] == L'{') {
        const auto dot = raw.find(L"}.");
        if (dot != std::wstring::npos) {
          return raw.substr(dot + 2);
        }
      }
      return raw;
    }

    /**
     * @brief Describe a `WAVEFORMATEX` mix format for logs and diagnostics.
     */
    struct mix_format_info_t {
      std::uint32_t sample_rate = 0;  ///< Mix sample rate in Hz.
      std::uint16_t channels = 0;  ///< Channel count.
      std::uint16_t bits_per_sample = 0;  ///< Bits per sample.
      bool is_float = false;  ///< True when IEEE float32; false when integer PCM.
      bool supported = false;  ///< True when float32 or 16-bit PCM.

      std::string label() const {
        return std::to_string(sample_rate) + "Hz/" + std::to_string(channels) + "ch/" +
               std::to_string(bits_per_sample) + "bit" + (is_float ? "-f32" : "-pcm");
      }
    };

    mix_format_info_t inspect_mix_format(const WAVEFORMATEX *fmt) {
      mix_format_info_t info {};
      if (!fmt) {
        return info;
      }
      info.sample_rate = fmt->nSamplesPerSec;
      info.channels = fmt->nChannels;
      info.bits_per_sample = fmt->wBitsPerSample;
      if (fmt->wFormatTag == WAVE_FORMAT_IEEE_FLOAT && fmt->wBitsPerSample == 32) {
        info.is_float = true;
        info.supported = true;
      } else if (fmt->wFormatTag == WAVE_FORMAT_PCM && fmt->wBitsPerSample == 16) {
        info.is_float = false;
        info.supported = true;
      } else if (fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE && fmt->cbSize >= 22) {
        const auto *ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE *>(fmt);
        if (std::memcmp(&ext->SubFormat, &kSubformatIeeeFloat, sizeof(GUID)) == 0 && fmt->wBitsPerSample == 32) {
          info.is_float = true;
          info.supported = true;
        } else if (std::memcmp(&ext->SubFormat, &kSubformatPcm, sizeof(GUID)) == 0 && fmt->wBitsPerSample == 16) {
          info.is_float = false;
          info.supported = true;
        }
      }
      return info;
    }

    /**
     * @brief Look up a single active playback device by full name or endpoint ID.
     * @param name Configured name or ID in UTF-16.
     * @return Matching device, or an empty pointer if missing or ambiguous.
     */
    com_ptr<IMMDevice> find_endpoint(const std::wstring &name) {
      com_ptr<IMMDeviceEnumerator> enumerator;
      com_ptr<IMMDeviceCollection> endpoints;
      UINT count = 0;
      if (FAILED(CoCreateInstance(CLSID_MMDeviceEnumerator, nullptr, CLSCTX_ALL, IID_IMMDeviceEnumerator, reinterpret_cast<void **>(&enumerator))) ||
          FAILED(enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &endpoints)) ||
          FAILED(endpoints->GetCount(&count))) {
        return {};
      }

      com_ptr<IMMDevice> match;
      for (UINT i = 0; i < count; ++i) {
        com_ptr<IMMDevice> endpoint;
        if (FAILED(endpoints->Item(i, &endpoint))) {
          continue;
        }

        LPWSTR id = nullptr;
        endpoint->GetId(&id);
        const bool id_matches = id && CompareStringOrdinal(id, -1, name.c_str(), -1, TRUE) == CSTR_EQUAL;
        CoTaskMemFree(id);
        if (id_matches) {
          return endpoint;
        }

        com_ptr<IPropertyStore> store;
        PROPVARIANT value {};
        if (SUCCEEDED(endpoint->OpenPropertyStore(STGM_READ, &store))) {
          store->GetValue(friendly_name, &value);
        }
        const bool name_matches = value.vt == VT_LPWSTR && value.pwszVal &&
                                  CompareStringOrdinal(value.pwszVal, -1, name.c_str(), -1, TRUE) == CSTR_EQUAL;
        PropVariantClear(&value);
        if (name_matches) {
          if (match) {
            return {};
          }
          match = std::move(endpoint);
        }
      }
      return match;
    }

    /**
     * @brief Inspect whether the paired virtual Capture endpoint shares the Render endpoint's mix format.
     */
    void inspect_paired_capture_format(
      IMMDevice *render_endpoint,
      const mix_format_info_t &render_fmt,
      std::string &capture_label_out,
      bool &mismatch_out
    ) {
      capture_label_out.clear();
      mismatch_out = false;
      if (!render_endpoint) {
        return;
      }

      com_ptr<IPropertyStore> render_store;
      if (FAILED(render_endpoint->OpenPropertyStore(STGM_READ, &render_store))) {
        return;
      }
      const auto render_adapter = normalize_adapter_id(read_prop_string(render_store.get(), iface_device_id));
      const auto render_iface = read_prop_string(render_store.get(), iface_friendly_name);

      com_ptr<IMMDeviceEnumerator> enumerator;
      com_ptr<IMMDeviceCollection> captures;
      UINT count = 0;
      if (FAILED(CoCreateInstance(CLSID_MMDeviceEnumerator, nullptr, CLSCTX_ALL, IID_IMMDeviceEnumerator, reinterpret_cast<void **>(&enumerator))) ||
          FAILED(enumerator->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, &captures)) ||
          FAILED(captures->GetCount(&count))) {
        return;
      }

      for (UINT i = 0; i < count; ++i) {
        com_ptr<IMMDevice> cap_dev;
        if (FAILED(captures->Item(i, &cap_dev))) {
          continue;
        }
        com_ptr<IPropertyStore> cap_store;
        if (FAILED(cap_dev->OpenPropertyStore(STGM_READ, &cap_store))) {
          continue;
        }
        const auto cap_adapter = normalize_adapter_id(read_prop_string(cap_store.get(), iface_device_id));
        const auto cap_iface = read_prop_string(cap_store.get(), iface_friendly_name);

        const bool same_adapter = !render_adapter.empty() &&
                                  CompareStringOrdinal(render_adapter.c_str(), -1, cap_adapter.c_str(), -1, TRUE) == CSTR_EQUAL;
        const bool same_iface = !render_iface.empty() &&
                                CompareStringOrdinal(render_iface.c_str(), -1, cap_iface.c_str(), -1, TRUE) == CSTR_EQUAL;
        if (!same_adapter && !same_iface) {
          continue;
        }

        com_ptr<IAudioClient> cap_client;
        WAVEFORMATEX *cap_mix = nullptr;
        if (SUCCEEDED(cap_dev->Activate(IID_IAudioClient, CLSCTX_ALL, nullptr, reinterpret_cast<void **>(&cap_client))) &&
            SUCCEEDED(cap_client->GetMixFormat(&cap_mix)) && cap_mix) {
          const auto cap_info = inspect_mix_format(cap_mix);
          capture_label_out = cap_info.label();
          CoTaskMemFree(cap_mix);
          mismatch_out = (cap_info.sample_rate != render_fmt.sample_rate || cap_info.channels != render_fmt.channels);
          return;
        }
      }
    }

    /**
     * @brief Write mono 48 kHz float32 samples into a WASAPI output buffer in the endpoint's native mix format.
     */
    void write_mono_f32_to_wasapi(
      const float *mono_48k,
      std::size_t src_frames,
      BYTE *dst,
      std::size_t dst_frames,
      const mix_format_info_t &fmt,
      std::vector<float> &scratch_f32
    ) {
      if (fmt.is_float) {
        webrtc_mic::mono_f32_to_interleaved(
          mono_48k,
          src_frames,
          sample_rate,
          reinterpret_cast<float *>(dst),
          dst_frames,
          fmt.sample_rate,
          fmt.channels
        );
        return;
      }

      const std::size_t total_samples = dst_frames * fmt.channels;
      if (scratch_f32.size() < total_samples) {
        scratch_f32.resize(total_samples);
      }
      webrtc_mic::mono_f32_to_interleaved(
        mono_48k,
        src_frames,
        sample_rate,
        scratch_f32.data(),
        dst_frames,
        fmt.sample_rate,
        fmt.channels
      );
      auto *out_i16 = reinterpret_cast<std::int16_t *>(dst);
      for (std::size_t i = 0; i < total_samples; ++i) {
        const long q = std::lround(static_cast<double>(std::clamp(scratch_f32[i], -1.0f, 1.0f)) * 32767.0);
        out_i16[i] = static_cast<std::int16_t>(std::clamp<long>(q, -32768L, 32767L));
      }
    }
  }  // namespace

  /**
   * @brief Hold a peer's legacy decoder and hand current PCM frames to the Windows render thread.
   */
  struct receiver_t::impl_t {
    struct queued_frame_t {
      clock_t::time_point time;  ///< Arrival time used to discard stale voice.
      pcm_t samples;  ///< Decoded 20 ms frame.
    };

    explicit impl_t(const std::string &name):
        device_name {utf_utils::from_utf8(name)},
        worker {[this](std::stop_token stop) {
          run(stop);
        }} {
    }

    void submit(const frame_t &frame) {
      if (last_sequence && !newer(frame.sequence, *last_sequence)) {
        return;
      }
      const auto now = clock_t::now();
      allowance = (std::min) (4.0, allowance + std::chrono::duration<double>(now - allowance_time).count() * 50.0);
      allowance_time = now;
      if (allowance < 1.0) {
        return;
      }
      allowance -= 1.0;

      if (!decoder) {
        decoder.reset(opus_decoder_create(sample_rate, 1, nullptr));
        if (!decoder) {
          return;
        }
      }

      queued_frame_t pcm {now, {}};
      if (opus_decode(decoder.get(), frame.opus.data(), static_cast<opus_int32>(frame.opus.size()), pcm.samples.data(), frame_samples, 0) != frame_samples) {
        return;
      }
      last_sequence = frame.sequence;
      {
        std::lock_guard lock {mutex};
        if (queue.size() == queue_capacity) {
          queue.pop_front();
        }
        queue.push_back(std::move(pcm));
      }
      wake.notify_one();
    }

    void run(std::stop_token stop) {
      com_scope_t com;
      if (FAILED(com.result)) {
        return;
      }
      bool reported_playback_failure = false;
      while (!stop.stop_requested()) {
        {
          std::unique_lock lock {mutex};
          if (!wake.wait(lock, stop, [&] {
                return !queue.empty();
              })) {
            return;
          }
        }
        std::unique_lock owner {playback_owner, std::try_to_lock};
        if (owner.owns_lock() && play(stop)) {
          reported_playback_failure = false;
          continue;
        }
        if (owner.owns_lock()) {
          if (!reported_playback_failure) {
            BOOST_LOG(warning) << "Remote microphone could not play to its configured Windows device";
            reported_playback_failure = true;
          }
          owner.unlock();
        }
        std::unique_lock lock {mutex};
        queue.clear();
        wake.wait_for(lock, stop, 500ms, [] {
          return false;
        });
      }
    }

    bool play(std::stop_token stop) {
      auto endpoint = find_endpoint(device_name);
      com_ptr<IAudioClient> client;
      com_ptr<IAudioRenderClient> render;
      handle_t ready {CreateEventW(nullptr, FALSE, FALSE, nullptr)};
      WAVEFORMATEX *raw_mix = nullptr;
      if (!endpoint || !ready || FAILED(endpoint->Activate(IID_IAudioClient, CLSCTX_ALL, nullptr, reinterpret_cast<void **>(&client))) ||
          FAILED(client->GetMixFormat(&raw_mix)) || !raw_mix) {
        return false;
      }
      auto free_mix = util::fail_guard([&] {
        CoTaskMemFree(raw_mix);
      });
      const auto mix_info = inspect_mix_format(raw_mix);
      if (!mix_info.supported) {
        return false;
      }

      UINT32 frames = 0;
      if (FAILED(client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, shared_buffer_duration, 0, raw_mix, nullptr)) ||
          FAILED(client->GetBufferSize(&frames)) ||
          FAILED(client->GetService(__uuidof(IAudioRenderClient), reinterpret_cast<void **>(&render))) ||
          FAILED(client->SetEventHandle(ready.get()))) {
        return false;
      }

      BYTE *pre_buf = nullptr;
      if (SUCCEEDED(render->GetBuffer(frames, &pre_buf))) {
        render->ReleaseBuffer(frames, AUDCLNT_BUFFERFLAGS_SILENT);
      }

      if (FAILED(client->Start())) {
        return false;
      }
      auto stop_client = util::fail_guard([&] {
        client->Stop();
      });
      std::stop_callback stop_wait {stop, [&] {
                                      SetEvent(ready.get());
                                    }};

      auto last_audio = clock_t::now();
      std::size_t offset = 0;
      std::optional<queued_frame_t> current;
      std::vector<std::int16_t> mono_i16;
      std::vector<float> mono_f32;
      std::vector<float> scratch;

      while (!stop.stop_requested()) {
        if (WaitForSingleObject(ready.get(), 250) != WAIT_OBJECT_0) {
          return stop.stop_requested();
        }
        if (stop.stop_requested() || clock_t::now() - last_audio >= idle_timeout) {
          break;
        }
        UINT32 padding = 0;
        if (FAILED(client->GetCurrentPadding(&padding))) {
          return false;
        }
        if (padding >= frames) {
          continue;
        }
        const auto count = frames - padding;
        const auto src_needed = static_cast<std::size_t>(std::ceil(static_cast<double>(count) * sample_rate / mix_info.sample_rate));
        mono_i16.resize(src_needed);
        mono_f32.resize(src_needed);
        if (fill(mono_i16, current, offset)) {
          last_audio = clock_t::now();
        }
        for (std::size_t i = 0; i < src_needed; ++i) {
          mono_f32[i] = static_cast<float>(mono_i16[i]) / 32768.0f;
        }

        BYTE *buffer = nullptr;
        if (FAILED(render->GetBuffer(count, &buffer))) {
          return false;
        }
        write_mono_f32_to_wasapi(mono_f32.data(), src_needed, buffer, count, mix_info, scratch);
        if (FAILED(render->ReleaseBuffer(count, 0))) {
          return false;
        }
      }
      return true;
    }

    bool fill(std::span<std::int16_t> output, std::optional<queued_frame_t> &current, std::size_t &offset) {
      bool has_audio = false;
      const auto now = clock_t::now();
      while (!output.empty()) {
        if (!current || offset == frame_samples || now - current->time > frame_lifetime) {
          std::lock_guard lock {mutex};
          while (!queue.empty() && now - queue.front().time > frame_lifetime) {
            queue.pop_front();
          }
          if (queue.empty()) {
            std::ranges::fill(output, std::int16_t {0});
            return has_audio;
          }
          current = std::move(queue.front());
          queue.pop_front();
          offset = 0;
        }
        const auto count = (std::min) (output.size(), current->samples.size() - offset);
        std::copy_n(current->samples.data() + offset, count, output.data());
        output = output.subspan(count);
        offset += count;
        has_audio = true;
      }
      return has_audio;
    }

    std::wstring device_name;  ///< Configured playback endpoint.
    util::safe_ptr<OpusDecoder, &opus_decoder_destroy> decoder;  ///< One Opus decoder per peer.
    std::optional<std::uint16_t> last_sequence;  ///< Last decoded frame number.
    clock_t::time_point allowance_time = clock_t::now();  ///< Time the rate limiter was last refilled.
    double allowance = 4.0;  ///< Frames currently allowed by the rate limiter.
    std::mutex mutex;  ///< Protects the PCM queue.
    std::condition_variable_any wake;  ///< Wakes the renderer when the peer starts sending.
    std::deque<queued_frame_t> queue;  ///< Pending PCM frames.
    std::jthread worker;  ///< Declared last so it stops before the queue is destroyed.
  };

  /**
   * @brief Hold one peer's WebRTC/NetEq session and render 10 ms pulled frames to WASAPI.
   */
  struct webrtc_receiver_t::impl_t {
    impl_t(std::string device, signal_sender_t sender):
        device_utf8 {std::move(device)},
        device_name {utf_utils::from_utf8(device_utf8)},
        signal_sender {std::move(sender)},
        render_worker {[this](std::stop_token stop) {
          run_render(stop);
        }},
        signal_worker {[this](std::stop_token stop) {
          run_signal(stop);
        }} {
    }

    ~impl_t() {
      signal_worker.request_stop();
      wake_signal.notify_all();
      if (signal_worker.joinable()) {
        signal_worker.join();
      }
      stop();
      render_worker.request_stop();
      wake_render.notify_all();
    }

    void stop() {
      {
        std::lock_guard lock {signal_queue_mutex};
        signal_queue.clear();
      }
      std::lock_guard lock {session_mutex};
      destroy_session_locked("stopped");
    }

    void handle_signal(const webrtc_mic::client_signal_t &signal) {
      if (signal.type == webrtc_mic::client_signal_type_e::mute) {
        if (signal.sid == current_sid.load(std::memory_order_acquire)) {
          muted.store(signal.muted, std::memory_order_release);
        }
        return;
      }
      if (signal.type == webrtc_mic::client_signal_type_e::gain) {
        if (signal.sid == current_sid.load(std::memory_order_acquire)) {
          gain_percent.store(signal.gain, std::memory_order_release);
        }
        return;
      }
      {
        std::lock_guard lock {signal_queue_mutex};
        if (signal_queue.size() >= 64) {
          signal_queue.pop_front();
        }
        signal_queue.push_back(signal);
      }
      wake_signal.notify_one();
    }

    void run_signal(std::stop_token stop) {
      while (!stop.stop_requested()) {
        webrtc_mic::client_signal_t sig {};
        {
          std::unique_lock lock {signal_queue_mutex};
          if (!wake_signal.wait(lock, stop, [&] {
                return !signal_queue.empty();
              })) {
            return;
          }
          sig = std::move(signal_queue.front());
          signal_queue.pop_front();
        }
        switch (sig.type) {
          case webrtc_mic::client_signal_type_e::offer:
            handle_offer(sig);
            break;
          case webrtc_mic::client_signal_type_e::candidate:
            handle_candidate(sig);
            break;
          case webrtc_mic::client_signal_type_e::stop:
            if (sig.sid == current_sid.load(std::memory_order_acquire)) {
              std::lock_guard lock {session_mutex};
              destroy_session_locked("client_stop");
            }
            break;
          case webrtc_mic::client_signal_type_e::stats_req:
            send_stats(sig.sid);
            break;
          case webrtc_mic::client_signal_type_e::mute:
          case webrtc_mic::client_signal_type_e::gain:
            break;
        }
      }
    }

    bool active() const noexcept {
      return current_sid.load(std::memory_order_acquire) != 0;
    }

    static void on_local_answer_cb(void *ctx, const char *sdp) {
      auto *self = static_cast<impl_t *>(ctx);
      if (!self || !sdp) {
        return;
      }
      const auto sid = self->current_sid.load(std::memory_order_acquire);
      if (sid == 0) {
        return;
      }
      auto msg = webrtc_mic::serialize_answer(sid, sdp);
      if (!msg.empty() && self->signal_sender) {
        self->signal_sender(std::move(msg));
      }
    }

    static void on_ice_candidate_cb(void *ctx, const char *mid, int mline, const char *candidate) {
      auto *self = static_cast<impl_t *>(ctx);
      if (!self || !candidate) {
        return;
      }
      const auto sid = self->current_sid.load(std::memory_order_acquire);
      if (sid == 0) {
        return;
      }
      auto msg = webrtc_mic::serialize_candidate(sid, mid ? mid : "", mline, candidate);
      if (!msg.empty() && self->signal_sender) {
        self->signal_sender(std::move(msg));
      }
    }

    static void on_state_change_cb(void *ctx, const char *state, const char *reason) {
      auto *self = static_cast<impl_t *>(ctx);
      if (!self || !state) {
        return;
      }
      const auto sid = self->current_sid.load(std::memory_order_acquire);
      if (sid == 0) {
        return;
      }
      auto msg = webrtc_mic::serialize_state(sid, state, reason ? reason : "");
      if (!msg.empty() && self->signal_sender) {
        self->signal_sender(std::move(msg));
      }
    }

    void destroy_session_locked(std::string_view reason) {
      const auto old_sid = current_sid.exchange(0, std::memory_order_acq_rel);
      has_session.store(false, std::memory_order_release);
      swm_session_t *to_destroy = nullptr;
      {
        std::lock_guard pull_lock {pull_mutex};
        to_destroy = swm_session;
        swm_session = nullptr;
      }
      if (to_destroy) {
        if (const auto *api = webrtc_mic::runtime_api()) {
          api->session_destroy(to_destroy);
        }
      }
      if (old_sid != 0 && signal_sender) {
        auto msg = webrtc_mic::serialize_state(old_sid, "stopped", reason);
        if (!msg.empty()) {
          signal_sender(std::move(msg));
        }
      }
    }

    void handle_offer(const webrtc_mic::client_signal_t &signal) {
      const auto *api = webrtc_mic::runtime_api();
      if (!api) {
        if (signal_sender) {
          signal_sender(webrtc_mic::serialize_state(signal.sid, "failed", "webrtc_runtime_unavailable"));
        }
        return;
      }

      std::lock_guard lock {session_mutex};
      if (swm_session) {
        destroy_session_locked("renegotiated");
      }

      muted.store(signal.muted, std::memory_order_release);
      gain_percent.store(signal.gain, std::memory_order_release);
      current_sid.store(signal.sid, std::memory_order_release);

      swm_config_t cfg {sizeof(swm_config_t), 0, 1};
      swm_callbacks_t cbs {
        sizeof(swm_callbacks_t),
        &impl_t::on_local_answer_cb,
        &impl_t::on_ice_candidate_cb,
        &impl_t::on_state_change_cb,
      };
      swm_session_t *created = api->session_create(&cfg, &cbs, this);
      if (!created) {
        current_sid.store(0, std::memory_order_release);
        if (signal_sender) {
          signal_sender(webrtc_mic::serialize_state(signal.sid, "failed", "session_create_failed"));
        }
        return;
      }

      {
        std::lock_guard pull_lock {pull_mutex};
        swm_session = created;
      }

      const int rc = api->set_remote_offer(created, signal.sdp.c_str());
      if (rc != 0) {
        destroy_session_locked("offer_failed");
        if (signal_sender) {
          signal_sender(webrtc_mic::serialize_state(signal.sid, "failed", "set_remote_offer_failed"));
        }
        return;
      }

      has_session.store(true, std::memory_order_release);
      wake_render.notify_one();
    }

    void handle_candidate(const webrtc_mic::client_signal_t &signal) {
      if (signal.sid != current_sid.load(std::memory_order_acquire)) {
        return;
      }
      const auto *api = webrtc_mic::runtime_api();
      if (!api) {
        return;
      }
      std::lock_guard lock {session_mutex};
      if (swm_session) {
        api->add_ice_candidate(swm_session, signal.mid.c_str(), signal.mline, signal.candidate.c_str());
      }
    }

    void send_stats(std::uint32_t req_sid) {
      nlohmann::json root = nlohmann::json::object();
      if (const auto *api = webrtc_mic::runtime_api()) {
        std::lock_guard lock {session_mutex};
        if (swm_session) {
          std::array<char, 4096> buf {};
          if (api->get_stats_json(swm_session, buf.data(), buf.size()) > 0) {
            auto parsed = nlohmann::json::parse(buf.data(), nullptr, false);
            if (!parsed.is_discarded()) {
              root["neteq"] = std::move(parsed);
            }
          }
        }
      }

      {
        std::lock_guard diag_lock {diag_mutex};
        root["sink"] = {
          {"kind", "wasapi"},
          {"device", device_utf8},
          {"renderFormat", render_format_label},
          {"captureFormat", capture_format_label},
          {"formatMismatch", format_mismatch},
          {"bufferFrames", buffer_frames_diag},
          {"periodMs", period_ms_diag},
          {"renderedFrames", rendered_frames.load(std::memory_order_relaxed)},
          {"underruns", underrun_events.load(std::memory_order_relaxed)},
          {"limitedSamples", last_limited_samples.load(std::memory_order_relaxed)},
          {"peak", last_peak.load(std::memory_order_relaxed)},
          {"rmsDbfs", last_rms_dbfs.load(std::memory_order_relaxed)},
          {"muted", muted.load(std::memory_order_relaxed)},
          {"gain", gain_percent.load(std::memory_order_relaxed)},
          {"active", active()},
        };
      }

      if (signal_sender) {
        auto msg = webrtc_mic::serialize_stats(req_sid, root);
        if (!msg.empty()) {
          signal_sender(std::move(msg));
        }
      }
    }

    void run_render(std::stop_token stop) {
      com_scope_t com;
      if (FAILED(com.result)) {
        return;
      }
      bool reported_failure = false;
      while (!stop.stop_requested()) {
        {
          std::unique_lock lock {render_mutex};
          if (!wake_render.wait(lock, stop, [&] {
                return has_session.load(std::memory_order_acquire);
              })) {
            return;
          }
        }

        std::unique_lock owner {playback_owner, std::try_to_lock};
        if (owner.owns_lock() && play_webrtc(stop)) {
          reported_failure = false;
          continue;
        }
        if (owner.owns_lock()) {
          if (!reported_failure) {
            BOOST_LOG(warning) << "WebRTC remote microphone could not open its configured Windows playback endpoint";
            reported_failure = true;
          }
          owner.unlock();
        }

        std::unique_lock lock {render_mutex};
        wake_render.wait_for(lock, stop, 500ms, [] {
          return false;
        });
      }
    }

    bool play_webrtc(std::stop_token stop) {
      const auto *api = webrtc_mic::runtime_api();
      if (!api) {
        return false;
      }

      auto endpoint = find_endpoint(device_name);
      com_ptr<IAudioClient> client;
      com_ptr<IAudioRenderClient> render;
      handle_t ready {CreateEventW(nullptr, FALSE, FALSE, nullptr)};
      WAVEFORMATEX *raw_mix = nullptr;
      if (!endpoint || !ready ||
          FAILED(endpoint->Activate(IID_IAudioClient, CLSCTX_ALL, nullptr, reinterpret_cast<void **>(&client))) ||
          FAILED(client->GetMixFormat(&raw_mix)) || !raw_mix) {
        return false;
      }
      auto free_mix = util::fail_guard([&] {
        CoTaskMemFree(raw_mix);
      });
      const auto mix_info = inspect_mix_format(raw_mix);
      if (!mix_info.supported) {
        return false;
      }

      REFERENCE_TIME default_period = 0;
      REFERENCE_TIME unused_min_period = 0;
      client->GetDevicePeriod(&default_period, &unused_min_period);
      (void) unused_min_period;

      std::string cap_label;
      bool fmt_mismatch = false;
      inspect_paired_capture_format(endpoint.get(), mix_info, cap_label, fmt_mismatch);
      if (fmt_mismatch) {
        BOOST_LOG(warning) << "Virtual microphone render format (" << mix_info.label()
                           << ") does not match its paired Windows recording format (" << cap_label
                           << "); align both in Windows Sound Settings to prevent driver-level distortion";
      }

      UINT32 frames = 0;
      if (FAILED(client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, shared_buffer_duration, 0, raw_mix, nullptr)) ||
          FAILED(client->GetBufferSize(&frames)) ||
          FAILED(client->GetService(__uuidof(IAudioRenderClient), reinterpret_cast<void **>(&render))) ||
          FAILED(client->SetEventHandle(ready.get()))) {
        return false;
      }

      {
        std::lock_guard diag_lock {diag_mutex};
        render_format_label = mix_info.label();
        capture_format_label = cap_label;
        format_mismatch = fmt_mismatch;
        buffer_frames_diag = frames;
        period_ms_diag = static_cast<double>(default_period) / 10000.0;
      }

      BYTE *pre_buf = nullptr;
      if (SUCCEEDED(render->GetBuffer(frames, &pre_buf))) {
        render->ReleaseBuffer(frames, AUDCLNT_BUFFERFLAGS_SILENT);
      }

      DWORD avrt_idx = 0;
      HANDLE avrt = AvSetMmThreadCharacteristicsW(L"Pro Audio", &avrt_idx);
      auto revert_avrt = util::fail_guard([&] {
        if (avrt) {
          AvRevertMmThreadCharacteristics(avrt);
        }
      });

      if (FAILED(client->Start())) {
        return false;
      }
      auto stop_client = util::fail_guard([&] {
        client->Stop();
      });
      std::stop_callback stop_wait {stop, [&] {
                                      SetEvent(ready.get());
                                    }};

      webrtc_mic::dsp_processor_t dsp;
      std::deque<float> fifo_48k;
      std::array<std::int16_t, SWM_FRAME_SAMPLES_10MS> neteq_i16 {};
      std::array<float, SWM_FRAME_SAMPLES_10MS> neteq_f32 {};
      std::vector<float> pull_chunk;
      std::vector<float> scratch;
      auto last_session_seen = clock_t::now();

      while (!stop.stop_requested()) {
        if (WaitForSingleObject(ready.get(), 250) != WAIT_OBJECT_0) {
          return stop.stop_requested();
        }
        if (stop.stop_requested()) {
          break;
        }
        if (!has_session.load(std::memory_order_acquire)) {
          if (clock_t::now() - last_session_seen >= idle_timeout) {
            break;
          }
        } else {
          last_session_seen = clock_t::now();
        }

        UINT32 padding = 0;
        if (FAILED(client->GetCurrentPadding(&padding))) {
          return false;
        }
        if (padding >= frames) {
          continue;
        }
        const auto count = frames - padding;
        const auto src_needed = static_cast<std::size_t>(std::ceil(static_cast<double>(count) * sample_rate / mix_info.sample_rate));

        while (fifo_48k.size() < src_needed) {
          int pulled = 0;
          int has_audio = 0;
          bool got_samples = false;
          {
            std::lock_guard pull_lock {pull_mutex};
            if (swm_session) {
              got_samples = api->pull_pcm_10ms(swm_session, neteq_i16.data(), neteq_i16.size(), &pulled, &has_audio) == 0;
            }
          }
          if (!got_samples || pulled <= 0) {
            std::ranges::fill(neteq_i16, std::int16_t {0});
          } else if (pulled < SWM_FRAME_SAMPLES_10MS) {
            std::fill(neteq_i16.begin() + pulled, neteq_i16.end(), std::int16_t {0});
          }
          (void) has_audio;
          const bool is_muted = muted.load(std::memory_order_acquire);
          const int gain = gain_percent.load(std::memory_order_acquire);
          dsp.process_to_float(neteq_i16.data(), neteq_f32.data(), SWM_FRAME_SAMPLES_10MS, is_muted, gain);
          fifo_48k.insert(fifo_48k.end(), neteq_f32.begin(), neteq_f32.end());
        }

        pull_chunk.resize(src_needed);
        for (std::size_t i = 0; i < src_needed; ++i) {
          pull_chunk[i] = fifo_48k.front();
          fifo_48k.pop_front();
        }

        BYTE *buffer = nullptr;
        if (FAILED(render->GetBuffer(count, &buffer))) {
          return false;
        }
        write_mono_f32_to_wasapi(pull_chunk.data(), src_needed, buffer, count, mix_info, scratch);
        if (FAILED(render->ReleaseBuffer(count, 0))) {
          return false;
        }

        rendered_frames.fetch_add(count, std::memory_order_relaxed);
        last_limited_samples.store(dsp.total_limited_samples(), std::memory_order_relaxed);
        last_peak.store(dsp.peak(), std::memory_order_relaxed);
        last_rms_dbfs.store(dsp.rms_dbfs(), std::memory_order_relaxed);
      }
      return true;
    }

    std::string device_utf8;  ///< Configured endpoint name/ID in UTF-8.
    std::wstring device_name;  ///< Configured endpoint name/ID in UTF-16.
    signal_sender_t signal_sender;  ///< Callback for sending encrypted 0x5513 signaling back to client.

    std::mutex session_mutex;  ///< Serializes signaling lifecycle operations (`offer`, `candidate`, `stop`, `stats`).
    std::mutex pull_mutex;  ///< Protects `swm_session` pointer between signaling teardown and audio pull.
    swm_session_t *swm_session = nullptr;  ///< Active WebRTC + NetEq session handle.
    std::atomic<std::uint32_t> current_sid {0};  ///< Active client microphone session ID.
    std::atomic<bool> has_session {false};  ///< True when a WebRTC session is open for audio pulling.
    std::atomic<bool> muted {false};  ///< Client mute state.
    std::atomic<int> gain_percent {webrtc_mic::default_gain_percent};  ///< Client gain slider percentage.

    std::mutex diag_mutex;  ///< Protects endpoint format diagnostics strings.
    std::string render_format_label;  ///< Active WASAPI render mix format description.
    std::string capture_format_label;  ///< Paired capture endpoint mix format description, if found.
    bool format_mismatch = false;  ///< True when paired capture endpoint mix format differs from render.
    std::uint32_t buffer_frames_diag = 0;  ///< Allocated WASAPI buffer size in frames.
    double period_ms_diag = 0.0;  ///< WASAPI default device period in ms.
    std::atomic<std::uint64_t> rendered_frames {0};  ///< Total frames delivered to WASAPI.
    std::atomic<std::uint64_t> underrun_events {0};  ///< Recorded underrun events.
    std::atomic<std::uint64_t> last_limited_samples {0};  ///< Samples shaped by post-NetEq soft limiter.
    std::atomic<float> last_peak {0.0f};  ///< Peak normalized amplitude rendered.
    std::atomic<double> last_rms_dbfs {-120.0};  ///< Output RMS in dBFS.

    std::mutex signal_queue_mutex;  ///< Protects pending signaling tasks.
    std::condition_variable_any wake_signal;  ///< Wakes the signaling worker.
    std::deque<webrtc_mic::client_signal_t> signal_queue;  ///< Pending signaling operations offloaded from ENet thread.

    std::mutex render_mutex;  ///< Synchronizes render worker wakeup.
    std::condition_variable_any wake_render;  ///< Wakes WASAPI worker when a session starts.
    std::jthread render_worker;  ///< Declared before signal_worker so signal_worker stops first on destruction.
    std::jthread signal_worker;  ///< Offloads WebRTC SDP/ICE/stats calls from ENet control thread.
  };

  bool available(const std::string &device) {
    if (device.empty()) {
      return false;
    }
    com_scope_t com;
    return (SUCCEEDED(com.result) || com.result == RPC_E_CHANGED_MODE) && bool(find_endpoint(utf_utils::from_utf8(device)));
  }

  receiver_t::receiver_t(const std::string &device):
      state {std::make_unique<impl_t>(device)} {
  }

  receiver_t::~receiver_t() = default;

  void receiver_t::submit(const frame_t &frame) {
    state->submit(frame);
  }

  webrtc_receiver_t::webrtc_receiver_t(const std::string &device, signal_sender_t signal_sender):
      state {std::make_unique<impl_t>(device, std::move(signal_sender))} {
  }

  webrtc_receiver_t::~webrtc_receiver_t() = default;

  void webrtc_receiver_t::handle_signal(const webrtc_mic::client_signal_t &signal) {
    state->handle_signal(signal);
  }

  void webrtc_receiver_t::stop() {
    state->stop();
  }

  bool webrtc_receiver_t::active() const noexcept {
    return state->active();
  }
}  // namespace remote_microphone
