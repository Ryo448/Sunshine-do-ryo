/**
 * @file src/platform/windows/remote_microphone.cpp
 * @brief Route a client's microphone into a dedicated WASAPI playback endpoint.
 */
// standard includes
#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <optional>
#include <thread>

// platform includes
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <windows.h>

// lib includes
#include <opus/opus.h>

// local includes
#include "src/logging.h"
#include "src/remote_microphone.h"
#include "src/utility.h"
#include "utf_utils.h"

namespace remote_microphone {
  namespace {
    using namespace std::chrono_literals;
    using clock_t = std::chrono::steady_clock;
    using pcm_t = std::array<std::int16_t, frame_samples>;
    constexpr int sample_rate = 48000;  ///< Fixed rate of the Duo microphone protocol.
    constexpr auto idle_timeout = 300ms;  ///< Silence before releasing the endpoint to another stream.
    constexpr auto frame_lifetime = 80ms;  ///< Maximum time a decoded frame can wait to be played.
    constexpr std::size_t queue_capacity = 3;  ///< Keeps the voice queue within 60 ms.
    constexpr PROPERTYKEY friendly_name {{0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 14};  ///< Windows friendly-name property.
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
     * @brief Look up a single active playback device by full name or endpoint ID.
     * @param name Configured name or ID in UTF-16.
     * @return Matching device, or an empty pointer if missing or ambiguous.
     */
    com_ptr<IMMDevice> find_endpoint(const std::wstring &name) {
      com_ptr<IMMDeviceEnumerator> enumerator;
      com_ptr<IMMDeviceCollection> endpoints;
      UINT count = 0;
      if (FAILED(CoCreateInstance(CLSID_MMDeviceEnumerator, nullptr, CLSCTX_ALL, IID_IMMDeviceEnumerator, reinterpret_cast<void **>(&enumerator))) || FAILED(enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &endpoints)) || FAILED(endpoints->GetCount(&count))) {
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
  }  // namespace

  /**
   * @brief Hold a peer's decoder and hand current PCM frames to the Windows render thread.
   */
  struct receiver_t::impl_t {
    struct queued_frame_t {
      clock_t::time_point time;  ///< Arrival time used to discard stale voice.
      pcm_t samples;  ///< Decoded 20 ms frame.
    };

    /**
     * @brief Initialize a receiver and start its idle worker.
     * @param name Exact configured device name or ID.
     */
    explicit impl_t(const std::string &name):
        device_name {utf_utils::from_utf8(name)},
        worker {[this](std::stop_token stop) {
          run(stop);
        }} {
    }

    /**
     * @brief Decode a frame after checking ordering and limiting the peer to its audio cadence.
     * @param frame Validated microphone packet.
     */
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

    /**
     * @brief Wait for microphone input and acquire exclusive use of the configured destination.
     * @param stop Signal raised when the peer disconnects.
     */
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

    /**
     * @brief Render queued PCM with WASAPI until silence, disconnect, or device loss.
     * @param stop Signal raised when the peer disconnects.
     * @return True on a normal stop or idle timeout, false on a playback failure.
     */
    bool play(std::stop_token stop) {
      auto endpoint = find_endpoint(device_name);
      com_ptr<IAudioClient> client;
      com_ptr<IAudioRenderClient> render;
      handle_t ready {CreateEventW(nullptr, FALSE, FALSE, nullptr)};
      UINT32 frames = 0;
      WAVEFORMATEX format {WAVE_FORMAT_PCM, 1, sample_rate, sample_rate * 2, 2, 16, 0};
      constexpr DWORD flags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                              AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
      if (!endpoint || !ready || FAILED(endpoint->Activate(IID_IAudioClient, CLSCTX_ALL, nullptr, reinterpret_cast<void **>(&client))) || FAILED(client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, 0, 0, &format, nullptr)) || FAILED(client->GetBufferSize(&frames)) || FAILED(client->GetService(__uuidof(IAudioRenderClient), reinterpret_cast<void **>(&render))) || FAILED(client->SetEventHandle(ready.get())) || FAILED(client->Start())) {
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
        BYTE *buffer = nullptr;
        if (FAILED(render->GetBuffer(count, &buffer))) {
          return false;
        }
        if (fill({reinterpret_cast<std::int16_t *>(buffer), count}, current, offset)) {
          last_audio = clock_t::now();
        }
        if (FAILED(render->ReleaseBuffer(count, 0))) {
          return false;
        }
      }
      return true;
    }

    /**
     * @brief Copy current audio into the playback buffer and pad underruns with silence.
     * @param output WASAPI buffer.
     * @param current Partially played frame, if any.
     * @param offset Position within the current frame.
     * @return True when the buffer contains microphone samples.
     */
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
}  // namespace remote_microphone
