/**
 * @file src/duomic.cpp
 * @brief Definitions for the bridge a client's microphone crosses into a Duo session.
 */

// standard includes
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

// local includes
#include "duomic.h"
#include "duomic_protocol.h"

#ifdef _WIN32
  // standard includes
  #include <algorithm>
  #include <array>
  #include <atomic>
  #include <chrono>
  #include <condition_variable>
  #include <cstring>
  #include <deque>
  #include <mutex>
  #include <stop_token>
  #include <thread>

  // platform includes
  #include <windows.h>
  #include <avrt.h>
  #include <mmsystem.h>

  // lib includes
  #include <nlohmann/json.hpp>
  #include <opus/opus.h>

  // local includes
  #include "duomic_echo.h"
  #include "logging.h"
  #include "platform/windows/webrtc_mic_dsp.h"
  #include "platform/windows/webrtc_mic_loader.h"

  #ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
    #define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
  #endif

namespace duomic {
  using namespace std::literals;

  namespace {
    /**
     * @brief 'DMC3' read little-endian: the third revision of the layout Duo lays out at the head of a bridge.
     */
    constexpr std::uint32_t bridge_magic = 0x33434D44;

    /**
     * @brief The layout revision this build of Sunshine writes.
     */
    constexpr std::uint32_t bridge_version = 3;

    /**
     * @brief How many slots a bridge holds, as Duo states it in the header.
     *
     * Sixteen slots of one frame each is a third of a second of voice, which is more than the session's mixer
     * needs in hand and little enough that a stalled reader wraps around rather than lags behind.
     */
    constexpr std::uint32_t bridge_slots = 16;

    /**
     * @brief How long a bridge may go without a heartbeat before it is taken for a session that has gone away.
     *
     * Duo beats at the bridge while the session lives. Past this, the slots belong to nobody and writing into
     * them is writing into a dead session's memory.
     */
    constexpr std::uint64_t bridge_stale_after_ms = 1500;

    /**
     * @brief How many frames the bridge will take back to back before it has to wait for the allowance to refill.
     */
    constexpr double burst_frames = 8;

    /**
     * @brief How much allowance refills per millisecond: the fifty frames a second the format sends.
     */
    constexpr double frames_per_millisecond = 0.05;

    /**
     * @brief The head of a bridge, as Duo lays it out.
     *
     * This layout is not Sunshine's to change. Duo creates the mapping, states the session it belongs to, and
     * keeps the heartbeat current; Sunshine only ever fills slots and says who filled them. The sizes below are
     * asserted because the reader on the other end is a separate program reading the same bytes.
     */
    struct alignas(8) bridge_header_t {
      std::uint32_t magic;  ///< 'DMC3', so a mapping left over from something else is not mistaken for a bridge.
      std::uint32_t version;  ///< Which layout the rest of these bytes are in.
      std::uint32_t session_id;  ///< The Windows session this bridge belongs to, which has to be the one Sunshine is running in.
      std::uint32_t slots;  ///< How many slots follow the header.
      volatile LONG sequence;  ///< The number of the last slot a writer filled, and the index the next slot takes.
      volatile LONG writer_pid;  ///< The process that claimed the right to fill the slots, or 0 while nobody has.
      volatile LONGLONG heartbeat;  ///< The tick count at which Duo last said this bridge is alive.
      unsigned char reserved[32];  ///< Left zero by Duo for a later revision of this layout.
    };

    /**
     * @brief One frame of voice, as a bridge holds it.
     */
    struct alignas(8) bridge_slot_t {
      volatile LONG stamp;  ///< Odd while this slot is being filled, the next even value once it holds a whole frame.
      std::uint32_t frames;  ///< How many samples `pcm` holds.
      std::uint64_t written_at;  ///< The tick count at which the frame went in.
      std::int16_t pcm[frame_samples];  ///< Mono samples at the session's 48 kHz.
    };

    /**
     * @brief A whole bridge, as it is mapped into this process.
     */
    struct bridge_t {
      bridge_header_t header;  ///< The head Duo laid out, which says what the rest of these bytes are.
      bridge_slot_t slots[bridge_slots];  ///< The frames a session can hold in hand, indexed by sequence number.
    };

    static_assert(sizeof(bridge_header_t) == 64);
    static_assert(sizeof(bridge_slot_t) == 1936);
    static_assert(sizeof(bridge_t) == 31040);

    /**
     * @brief One process's view of a session's bridge, opened when a frame needs it and dropped when it goes stale.
     */
    class bridge_mapping_t {
    public:
      /**
       * @brief Name the bridge this view will open.
       *
       * @param mapping_name The bridge to open, or nothing to take the one Duo lays out for this Windows session.
       */
      explicit bridge_mapping_t(std::string mapping_name = {}):
          mapping_name {std::move(mapping_name)} {
      }

      bridge_mapping_t(const bridge_mapping_t &) = delete;
      bridge_mapping_t &operator=(const bridge_mapping_t &) = delete;

      /**
       * @brief Unmap and close whatever this view was holding.
       */
      ~bridge_mapping_t() {
        close();
      }

      /**
       * @brief Make sure the bridge is open, and open it if it is not.
       *
       * A bridge that was open and has stopped beating is closed and looked for again, which is how a stream
       * that outlived its Duo session stops writing into it, and how a stream that started before the session's
       * bridge existed begins writing into it as soon as one does.
       *
       * @return `true` when the bridge is open and belongs to a session that is still alive.
       */
      bool open() {
        if (fresh()) {
          return true;
        }

        close();

        if (!ProcessIdToSessionId(GetCurrentProcessId(), &session_id) || session_id == 0) {
          return false;
        }

        const auto name = mapping_name.empty() ? "Global\\DuoMic.Sunshine." + std::to_string(session_id) : mapping_name;
        handle = OpenFileMappingA(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, name.c_str());
        if (!handle) {
          return false;
        }

        view = static_cast<bridge_t *>(MapViewOfFile(handle, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(bridge_t)));
        if (!view) {
          close();

          return false;
        }

        if (!fresh()) {
          close();

          return false;
        }

        return true;
      }

      /**
       * @brief The bridge this view holds.
       *
       * @return The mapped bridge, or `nullptr` when there is none open.
       */
      bridge_t *get() const noexcept {
        return view;
      }

    private:
      /**
       * @brief Check that what is mapped here is a bridge, for this session, that is still being kept alive.
       *
       * @return `true` when the bridge may be written to.
       */
      bool fresh() const noexcept {
        if (!view || view->header.magic != bridge_magic || view->header.version != bridge_version || view->header.session_id != session_id || view->header.slots != bridge_slots) {
          return false;
        }

        const auto heartbeat = std::uint64_t(InterlockedCompareExchange64(&view->header.heartbeat, 0, 0));
        const auto now = GetTickCount64();

        return heartbeat <= now && now - heartbeat < bridge_stale_after_ms;
      }

      /**
       * @brief Unmap the bridge and close its handle, leaving nothing mapped.
       */
      void close() noexcept {
        if (view) {
          UnmapViewOfFile(view);
        }
        if (handle) {
          CloseHandle(handle);
        }

        view = nullptr;
        handle = nullptr;
      }

      std::string mapping_name;  ///< The bridge to open, or nothing for the one Duo lays out for this Windows session.
      HANDLE handle {};  ///< Handle to the mapping, once it is open.
      bridge_t *view {};  ///< The mapping, once it is mapped.
      DWORD session_id {};  ///< The Windows session this process is running in.
    };

    /**
     * @brief Which stream, if any, currently holds the pen on a session's bridge.
     *
     * A Windows session has one bridge, so two streams in one process cannot both feed it: whichever forwards
     * the first frame holds it until that stream's bridge goes away with it. The identity is the address of the
     * owning stream's state, which is only ever compared to itself.
     */
    std::atomic<const void *> bridge_owner {};

    /**
     * @brief Whether the process holding a session's writer claim has stopped existing.
     *
     * @param pid The process named in the bridge header.
     * @return `true` when that process cannot be opened, or has exited. A pid that cannot be opened is taken
     *         for gone rather than for a process this one is not allowed to look at: the claim is only ever
     *         held by another sunshine.exe, which this one is entitled to open.
     */
    bool writer_is_gone(LONG pid) {
      HANDLE writer = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
      if (writer == nullptr) {
        return true;
      }

      const bool exited = WaitForSingleObject(writer, 0) == WAIT_OBJECT_0;
      CloseHandle(writer);

      return exited;
    }
  }  // namespace

  /**
   * @brief The state one stream's microphone bridge holds: a bridge to write to, a decoder, and the frame
   *        numbers it has already taken.
   */
  struct microphone_t::impl_t {
    /**
     * @param mapping_name The bridge to write to, or nothing for the one Duo lays out for this Windows session.
     */
    explicit impl_t(std::string mapping_name):
        bridge {std::move(mapping_name)} {
    }

    /**
     * @brief Give up the claim on the bridge, and destroy the decoder.
     */
    ~impl_t() {
      const void *owner = this;
      if (bridge_owner.compare_exchange_strong(owner, nullptr) && bridge.get()) {
        InterlockedCompareExchange(&bridge.get()->header.writer_pid, 0, LONG(GetCurrentProcessId()));
      }

      if (decoder) {
        opus_decoder_destroy(decoder);
      }
    }

    /**
     * @brief Decode one frame and fill the next slot with it.
     *
     * @param payload The control-stream payload holding the frame.
     */
    void submit(std::string_view payload) {
      if (!bridge.open()) {
        if (!warned_no_bridge) {
          warned_no_bridge = true;
          BOOST_LOG(debug) << "The client sent microphone audio, but no Duo session is waiting for it"sv;
        }

        return;
      }

      frame_t frame {};
      if (!parse({reinterpret_cast<const unsigned char *>(payload.data()), payload.size()}, frame) || (have_sequence && !newer(frame.sequence, last_sequence))) {
        return;
      }

      // The format sends fifty frames a second and a bridge holds sixteen slots. A client that sends faster
      // than its own cadence has the surplus refused, so that a flood cannot push a session's own audio out of
      // the ring.
      const auto now = GetTickCount64();
      allowance = (std::min) (burst_frames, allowance + double(now - allowance_time) * frames_per_millisecond);
      allowance_time = now;
      if (allowance < 1) {
        return;
      }
      allowance -= 1;

      const void *owner = nullptr;
      if (!bridge_owner.compare_exchange_strong(owner, this) && owner != this) {
        return;
      }

      const auto pid = LONG(GetCurrentProcessId());
      auto writer = InterlockedCompareExchange(&bridge.get()->header.writer_pid, pid, 0);
      if (writer != 0 && writer != pid) {
        // A claim left behind by a process that no longer exists is held by nobody. Duo stops a sunshine.exe
        // with TerminateProcess rather than asking it to leave, and a stream that ends that way never reaches
        // the code that gives the claim back. Without this, the next sunshine.exe started in the same session
        // - and Duo restarts it whenever an instance's configuration changes - would be refused a bridge whose
        // only writer has been dead since its client went away.
        if (writer_is_gone(writer)) {
          writer = InterlockedCompareExchange(&bridge.get()->header.writer_pid, pid, writer);
        }

        if (writer != pid) {
          if (!warned_other_writer) {
            warned_other_writer = true;
            BOOST_LOG(warning) << "Another process is already the microphone for this Duo session"sv;
          }

          return;
        }
      }

      if (!decoder) {
        int error = OPUS_OK;
        decoder = opus_decoder_create(48000, 1, &error);
        if (!decoder || error != OPUS_OK) {
          BOOST_LOG(warning) << "Couldn't create the microphone decoder"sv;

          return;
        }
      }

      // The frame size comes from the format and never from the frame, so a stated length cannot make the
      // decoder write past the samples it was given.
      const auto decoded = opus_decode(decoder, frame.opus.data(), int(frame.opus.size()), pcm.data(), frame_samples, 0);
      if (decoded != frame_samples) {
        return;
      }

      have_sequence = true;
      last_sequence = frame.sequence;

      auto &header = bridge.get()->header;
      const auto sequence = std::uint32_t(InterlockedCompareExchange(&header.sequence, 0, 0)) + 1;
      auto &slot = bridge.get()->slots[sequence % bridge_slots];

      // A slot is read while it is being written, so the stamp says whether what is in it is a whole frame:
      // odd while it is being filled, the next even value once it is.
      InterlockedExchange(&slot.stamp, LONG(sequence * 2 + 1));
      slot.frames = frame_samples;
      slot.written_at = now;
      std::memcpy(slot.pcm, pcm.data(), sizeof(slot.pcm));

      // Whatever goes into a session comes back in the audio captured from it, so it is kept as a reference to
      // take back out.
      echo_reference().record(pcm.data(), frame_samples);

      MemoryBarrier();
      InterlockedExchange(&slot.stamp, LONG(sequence * 2 + 2));
      InterlockedExchange(&header.sequence, LONG(sequence));

      if (!forwarded_any) {
        forwarded_any = true;
        BOOST_LOG(debug) << "Forwarding the client's microphone into the Duo session"sv;
      }
    }

    bridge_mapping_t bridge;  ///< This stream's view of the session's bridge.
    OpusDecoder *decoder {};  ///< The mono 48 kHz decoder, created on the first frame that needs one.
    bool have_sequence {};  ///< Whether a frame has been accepted, so whether a sequence number has a predecessor to be late against.
    std::uint16_t last_sequence {};  ///< The sequence number of the last frame accepted.
    double allowance = burst_frames;  ///< Frames this stream may still write before it has to wait.
    std::uint64_t allowance_time = GetTickCount64();  ///< The tick count the allowance was last refilled at.
    std::array<std::int16_t, frame_samples> pcm {};  ///< The samples one frame decodes into.
    bool warned_no_bridge {};  ///< Whether the absence of a bridge has been mentioned yet.
    bool warned_other_writer {};  ///< Whether another process holding the bridge has been mentioned yet.
    bool forwarded_any {};  ///< Whether a frame has ever been written, so that the first one is worth mentioning.
  };

  /**
   * @brief libwebrtc/NetEq session, async signaling worker, and monotonic 20 ms DMC3 bridge writer.
   */
  struct webrtc_microphone_t::impl_t {
    /**
     * @brief Command processed on the signaling worker so ENet callbacks never block on SDP/ICE.
     */
    struct signal_job_t {
      webrtc_mic::client_signal_t signal;  ///< Signal to execute.
    };

    /**
     * @brief Initialize signaling callback, optional test mapping name, and start worker thread.
     */
    impl_t(signal_sender_t sender, std::string mapping_name):
        signal_sender {std::move(sender)},
        bridge {std::move(mapping_name)},
        signal_worker {[this](std::stop_token st) {
          signal_loop(std::move(st));
        }} {
    }

    /**
     * @brief Stop workers and release DMC3 writer claim and NetEq session cleanly.
     */
    ~impl_t() {
      signal_worker.request_stop();
      signal_cv.notify_all();
      if (signal_worker.joinable()) {
        signal_worker.join();
      }
      stop();
    }

    /**
     * @brief Enqueue an incoming client signal for execution on `signal_worker`.
     */
    void handle_signal(const webrtc_mic::client_signal_t &signal) {
      if (signal.type == webrtc_mic::client_signal_type_e::mute) {
        muted.store(signal.muted, std::memory_order_release);
      } else if (signal.type == webrtc_mic::client_signal_type_e::gain) {
        gain_percent.store(std::clamp(signal.gain, webrtc_mic::min_gain_percent, webrtc_mic::max_gain_percent), std::memory_order_release);
      } else if (signal.type == webrtc_mic::client_signal_type_e::stop) {
        has_session.store(false, std::memory_order_release);
      } else if (signal.type == webrtc_mic::client_signal_type_e::offer) {
        muted.store(signal.muted, std::memory_order_release);
        gain_percent.store(std::clamp(signal.gain, webrtc_mic::min_gain_percent, webrtc_mic::max_gain_percent), std::memory_order_release);
        current_sid.store(signal.sid, std::memory_order_release);
        has_session.store(true, std::memory_order_release);
      }

      {
        std::lock_guard lock {signal_mutex};
        if (signal.type == webrtc_mic::client_signal_type_e::offer ||
            signal.type == webrtc_mic::client_signal_type_e::stop) {
          signal_queue.clear();
        }
        signal_queue.push_back(signal_job_t {signal});
      }
      signal_cv.notify_one();
    }

    /**
     * @brief Stop the WebRTC writer and session and immediately release the bridge claim.
     */
    void stop() {
      has_session.store(false, std::memory_order_release);
      current_sid.store(0, std::memory_order_release);
      stop_writer();
      destroy_webrtc_session();
    }

    /**
     * @brief Return whether a WebRTC session is currently active.
     */
    bool active() const noexcept {
      return has_session.load(std::memory_order_acquire);
    }

  private:
    static void on_answer_cb(void *ctx, const char *sdp) {
      auto *self = static_cast<impl_t *>(ctx);
      if (self && sdp) {
        const auto sid = self->current_sid.load(std::memory_order_acquire);
        if (sid != 0) {
          self->emit_signal(webrtc_mic::serialize_answer(sid, sdp));
        }
      }
    }

    static void on_ice_cb(void *ctx, const char *mid, int mline, const char *candidate) {
      auto *self = static_cast<impl_t *>(ctx);
      if (self && candidate) {
        const auto sid = self->current_sid.load(std::memory_order_acquire);
        if (sid != 0) {
          self->emit_signal(webrtc_mic::serialize_candidate(sid, mid ? mid : "", mline, candidate));
        }
      }
    }

    static void on_state_cb(void *ctx, const char *state_str, const char *reason) {
      auto *self = static_cast<impl_t *>(ctx);
      if (self && state_str) {
        const auto sid = self->current_sid.load(std::memory_order_acquire);
        if (sid != 0) {
          self->emit_signal(webrtc_mic::serialize_state(sid, state_str, reason ? reason : ""));
        }
      }
    }

    void emit_signal(std::string payload) {
      if (!payload.empty() && signal_sender) {
        signal_sender(std::move(payload));
      }
    }

    void ensure_writer_started() {
      if (writer_thread.joinable()) {
        return;
      }
      writer_thread = std::jthread {[this](std::stop_token st) {
        writer_loop(std::move(st));
      }};
    }

    void stop_writer() {
      if (writer_thread.joinable()) {
        writer_thread.request_stop();
        writer_thread.join();
      }
    }

    void destroy_webrtc_session_locked() {
      swm_session_t *to_destroy = nullptr;
      const webrtc_mic::capi_table_t *destroy_api = nullptr;
      {
        std::lock_guard lock {pull_mutex};
        to_destroy = swm_session;
        destroy_api = api;
        swm_session = nullptr;
        api = nullptr;
      }
      if (to_destroy && destroy_api) {
        destroy_api->session_destroy(to_destroy);
      }
    }

    void destroy_webrtc_session() {
      std::lock_guard lock {session_mutex};
      destroy_webrtc_session_locked();
    }

    bool recreate_webrtc_session_locked(std::uint32_t sid) {
      destroy_webrtc_session_locked();
      const auto *loaded = webrtc_mic::runtime_api();
      if (!loaded) {
        emit_signal(webrtc_mic::serialize_state(sid, "failed", "webrtc_dll_unavailable"));
        return false;
      }

      const swm_config_t cfg {
        sizeof(swm_config_t),
        0,
        1,
      };
      const swm_callbacks_t cbs {
        sizeof(swm_callbacks_t),
        &impl_t::on_answer_cb,
        &impl_t::on_ice_cb,
        &impl_t::on_state_cb,
      };

      auto *created = loaded->session_create(&cfg, &cbs, this);
      if (!created) {
        emit_signal(webrtc_mic::serialize_state(sid, "failed", "session_create_failed"));
        return false;
      }

      {
        std::lock_guard lock {pull_mutex};
        api = loaded;
        swm_session = created;
      }
      return true;
    }

    void send_stats_snapshot(std::uint32_t sid) {
      std::string stats_raw = "{}";
      {
        std::lock_guard lock {session_mutex};
        if (api && swm_session) {
          std::array<char, 4096> buf {};
          const int written = api->get_stats_json(swm_session, buf.data(), buf.size());
          if (written > 0) {
            stats_raw.assign(buf.data(), static_cast<std::size_t>(written));
          }
        }
      }

      auto doc = nlohmann::json::parse(stats_raw, nullptr, false);
      if (doc.is_discarded() || !doc.is_object()) {
        doc = nlohmann::json::object();
      }
      doc["sink"] = "duo_dmc3_bridge";
      doc["muted"] = muted.load(std::memory_order_acquire);
      doc["gainPercent"] = gain_percent.load(std::memory_order_acquire);
      doc["framesWritten20ms"] = frames_written.load(std::memory_order_acquire);
      doc["samplesWritten"] = samples_written.load(std::memory_order_acquire);
      doc["bridgeUnavailableTicks"] = bridge_unavailable_ticks.load(std::memory_order_acquire);
      doc["bridgeContendedTicks"] = bridge_contended_ticks.load(std::memory_order_acquire);
      doc["maxWriteIntervalMs"] = static_cast<double>(max_interval_us.load(std::memory_order_acquire)) / 1000.0;
      const auto ticks = frames_written.load(std::memory_order_acquire);
      doc["avgWriteIntervalMs"] = ticks > 1 ? (static_cast<double>(total_interval_us.load(std::memory_order_acquire)) / static_cast<double>(ticks - 1)) / 1000.0 : 20.0;

      emit_signal(webrtc_mic::serialize_stats(sid, doc));
    }

    void signal_loop(std::stop_token stop) {
      while (!stop.stop_requested()) {
        signal_job_t job {};
        {
          std::unique_lock lock {signal_mutex};
          signal_cv.wait(lock, [&] {
            return stop.stop_requested() || !signal_queue.empty();
          });
          if (stop.stop_requested()) {
            break;
          }
          job = std::move(signal_queue.front());
          signal_queue.pop_front();
        }

        const auto &sig = job.signal;
        if (sig.type == webrtc_mic::client_signal_type_e::stop) {
          stop_writer();
          destroy_webrtc_session();
          emit_signal(webrtc_mic::serialize_state(sig.sid, "stopped", "client_stop"));
          continue;
        }

        if (sig.type == webrtc_mic::client_signal_type_e::offer) {
          std::lock_guard session_lock {session_mutex};
          if (!recreate_webrtc_session_locked(sig.sid)) {
            continue;
          }
          if (api && swm_session) {
            if (api->set_remote_offer(swm_session, sig.sdp.c_str()) != 0) {
              destroy_webrtc_session_locked();
              emit_signal(webrtc_mic::serialize_state(sig.sid, "failed", "set_remote_offer_failed"));
            } else {
              ensure_writer_started();
            }
          }
          continue;
        }

        if (sig.type == webrtc_mic::client_signal_type_e::candidate) {
          if (sig.sid != current_sid.load(std::memory_order_acquire)) {
            continue;
          }
          std::lock_guard session_lock {session_mutex};
          if (api && swm_session) {
            api->add_ice_candidate(swm_session, sig.mid.c_str(), sig.mline, sig.candidate.c_str());
          }
          continue;
        }

        if (sig.type == webrtc_mic::client_signal_type_e::stats_req) {
          send_stats_snapshot(sig.sid);
        }
      }
    }

    /**
     * @brief Push one NetEq-paced 20 ms frame (`2 x 480 = 960` samples) into Duo's DMC3 bridge every 20.0 ms.
     */
    void writer_loop(std::stop_token stop) {
      timeBeginPeriod(1);
      DWORD avrt_idx = 0;
      HANDLE avrt = AvSetMmThreadCharacteristicsW(L"Pro Audio", &avrt_idx);

      HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
      if (!timer) {
        timer = CreateWaitableTimerW(nullptr, TRUE, nullptr);
      }

      auto cleanup = [&] {
        const void *owner = this;
        if (bridge_owner.compare_exchange_strong(owner, nullptr) && bridge.get()) {
          InterlockedCompareExchange(&bridge.get()->header.writer_pid, 0, LONG(GetCurrentProcessId()));
        }
        if (timer) {
          CloseHandle(timer);
        }
        if (avrt) {
          AvRevertMmThreadCharacteristics(avrt);
        }
        timeEndPeriod(1);
      };

      LARGE_INTEGER freq {};
      QueryPerformanceFrequency(&freq);
      LARGE_INTEGER next_deadline {};
      QueryPerformanceCounter(&next_deadline);
      const LONGLONG period_counts = (freq.QuadPart * 20) / 1000;

      LARGE_INTEGER prev_write_qpc {};
      bool have_prev_write = false;
      bool warned_no_bridge = false;
      bool warned_other_writer = false;
      bool forwarded_any = false;

      webrtc_mic::dsp_processor_t dsp;
      std::array<std::int16_t, SWM_FRAME_SAMPLES_10MS> half_pcm {};
      std::array<std::int16_t, frame_samples> frame_pcm {};

      while (!stop.stop_requested()) {
        next_deadline.QuadPart += period_counts;
        LARGE_INTEGER now_qpc {};
        QueryPerformanceCounter(&now_qpc);
        const LONGLONG remaining_counts = next_deadline.QuadPart - now_qpc.QuadPart;
        if (remaining_counts > 0) {
          const LONGLONG wait_100ns = -((remaining_counts * 10000000LL) / freq.QuadPart);
          if (timer && wait_100ns < 0) {
            LARGE_INTEGER due {};
            due.QuadPart = wait_100ns;
            if (SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) {
              WaitForSingleObject(timer, 40);
            }
          } else {
            Sleep(static_cast<DWORD>(std::max<LONGLONG>(1, (remaining_counts * 1000) / freq.QuadPart)));
          }
        } else if (-remaining_counts > period_counts * 4) {
          // Resync monotonic phase if the thread was suspended longer than 80 ms.
          next_deadline = now_qpc;
        }

        if (stop.stop_requested()) {
          break;
        }

        // Pull two sequential 10 ms frames from NetEq -> steady 960-sample (20 ms) frame regardless of bridge state
        // so NetEq's adaptive jitter clock advances monotonically.
        for (int half = 0; half < 2; ++half) {
          int pulled = 0;
          int has_audio = 0;
          bool got_samples = false;
          {
            std::lock_guard lock {pull_mutex};
            if (api && swm_session) {
              got_samples = api->pull_pcm_10ms(swm_session, half_pcm.data(), half_pcm.size(), &pulled, &has_audio) == 0;
            }
          }
          if (!got_samples || pulled <= 0) {
            std::ranges::fill(half_pcm, std::int16_t {0});
          } else if (pulled < SWM_FRAME_SAMPLES_10MS) {
            std::fill(half_pcm.begin() + pulled, half_pcm.end(), std::int16_t {0});
          }
          (void) has_audio;
          std::memcpy(frame_pcm.data() + static_cast<std::size_t>(half) * SWM_FRAME_SAMPLES_10MS, half_pcm.data(), sizeof(half_pcm));
        }

        const bool is_muted = muted.load(std::memory_order_acquire);
        const int gain = gain_percent.load(std::memory_order_acquire);
        dsp.process_to_int16(frame_pcm.data(), frame_pcm.data(), frame_pcm.size(), is_muted, gain);

        if (!bridge.open()) {
          bridge_unavailable_ticks.fetch_add(1, std::memory_order_relaxed);
          const void *owner = this;
          bridge_owner.compare_exchange_strong(owner, nullptr);
          if (!warned_no_bridge) {
            warned_no_bridge = true;
            BOOST_LOG(debug) << "WebRTC mic running, waiting for a live Duo DMC3 bridge in this session"sv;
          }
          continue;
        }

        const void *owner = nullptr;
        if (!bridge_owner.compare_exchange_strong(owner, this) && owner != this) {
          bridge_contended_ticks.fetch_add(1, std::memory_order_relaxed);
          continue;
        }

        const auto pid = LONG(GetCurrentProcessId());
        auto writer = InterlockedCompareExchange(&bridge.get()->header.writer_pid, pid, 0);
        if (writer != 0 && writer != pid) {
          if (writer_is_gone(writer)) {
            writer = InterlockedCompareExchange(&bridge.get()->header.writer_pid, pid, writer);
          }
          if (writer != pid) {
            bridge_contended_ticks.fetch_add(1, std::memory_order_relaxed);
            if (!warned_other_writer) {
              warned_other_writer = true;
              BOOST_LOG(warning) << "Another process is already the microphone for this Duo session"sv;
            }
            continue;
          }
        }

        auto &header = bridge.get()->header;
        const auto sequence = std::uint32_t(InterlockedCompareExchange(&header.sequence, 0, 0)) + 1u;
        auto &slot = bridge.get()->slots[sequence % bridge_slots];

        InterlockedExchange(&slot.stamp, LONG(sequence * 2u + 1u));
        slot.frames = frame_samples;
        slot.written_at = GetTickCount64();
        std::memcpy(slot.pcm, frame_pcm.data(), sizeof(slot.pcm));

        echo_reference().record(frame_pcm.data(), frame_samples);

        MemoryBarrier();
        InterlockedExchange(&slot.stamp, LONG(sequence * 2u + 2u));
        InterlockedExchange(&header.sequence, LONG(sequence));

        LARGE_INTEGER write_qpc {};
        QueryPerformanceCounter(&write_qpc);
        if (have_prev_write) {
          const auto delta_us = static_cast<std::uint64_t>(((write_qpc.QuadPart - prev_write_qpc.QuadPart) * 1000000LL) / freq.QuadPart);
          total_interval_us.fetch_add(delta_us, std::memory_order_relaxed);
          auto prev_max = max_interval_us.load(std::memory_order_relaxed);
          while (delta_us > prev_max && !max_interval_us.compare_exchange_weak(prev_max, delta_us, std::memory_order_relaxed)) {
          }
        }
        prev_write_qpc = write_qpc;
        have_prev_write = true;

        frames_written.fetch_add(1, std::memory_order_relaxed);
        samples_written.fetch_add(frame_samples, std::memory_order_relaxed);

        if (!forwarded_any) {
          forwarded_any = true;
          BOOST_LOG(debug) << "Forwarding WebRTC/NetEq microphone into the Duo session"sv;
        }
      }

      cleanup();
    }

    signal_sender_t signal_sender;  ///< Sends encrypted `0x5513` responses back to the client.
    bridge_mapping_t bridge;  ///< This stream's view of the Duo DMC3 bridge.

    std::mutex session_mutex;  ///< Serializes signaling, stats queries, and session lifecycle transitions.
    std::mutex pull_mutex;  ///< Protects `api` / `swm_session` across signaling and writer threads.
    const webrtc_mic::capi_table_t *api {};  ///< Loaded libwebrtc C ABI function pointers.
    swm_session_t *swm_session {};  ///< Active libwebrtc + NetEq session handle.

    std::atomic<bool> has_session {false};  ///< True while an active/negotiating WebRTC sid exists.
    std::atomic<std::uint32_t> current_sid {0};  ///< Monotonic client mic generation ID.
    std::atomic<bool> muted {false};  ///< Current user mute flag.
    std::atomic<int> gain_percent {webrtc_mic::default_gain_percent};  ///< User gain percentage (0..300).

    std::atomic<std::uint64_t> frames_written {0};  ///< Total 20 ms frames written into Duo's DMC3 bridge.
    std::atomic<std::uint64_t> samples_written {0};  ///< Total mono 48 kHz samples written into Duo's DMC3 bridge.
    std::atomic<std::uint64_t> bridge_unavailable_ticks {0};  ///< Ticks skipped because DMC3 bridge was not live.
    std::atomic<std::uint64_t> bridge_contended_ticks {0};  ///< Ticks skipped because another stream held writer_pid.
    std::atomic<std::uint64_t> max_interval_us {0};  ///< Maximum observed inter-write interval in microseconds.
    std::atomic<std::uint64_t> total_interval_us {0};  ///< Cumulative inter-write interval for average cadence reporting.

    std::mutex signal_mutex;  ///< Guards `signal_queue`.
    std::condition_variable signal_cv;  ///< Wakes `signal_worker`.
    std::deque<signal_job_t> signal_queue;  ///< Bounded async signaling work queue.

    std::jthread writer_thread;  ///< Monotonic 20 ms DMC3 writer thread (destroyed before pull_mutex / swm_session).
    std::jthread signal_worker;  ///< Async signaling worker thread.
  };

  bool available() {
    bridge_mapping_t bridge;

    return bridge.open();
  }

  #ifdef SUNSHINE_TESTS
  namespace tests {
    /**
     * @brief Whether a bridge by the name given is laid out, for this Windows session, and still beating.
     *
     * @param mapping_name The bridge to look for, in the form `OpenFileMapping` takes it.
     * @return What `available()` answers for a bridge laid out under that name.
     */
    bool bridge_is_live(const std::string &mapping_name) {
      bridge_mapping_t bridge {mapping_name};

      return bridge.open();
    }
  }  // namespace tests
  #endif
}  // namespace duomic
#else
namespace duomic {
  /**
   * @brief Nothing, because nowhere else has a bridge for a client's microphone to cross into.
   */
  struct microphone_t::impl_t {
    /**
     * @param mapping_name Ignored: nowhere else has a bridge to write to.
     */
    explicit impl_t(std::string mapping_name) {
      (void) mapping_name;
    }

    /**
     * @brief Refuse the frame: nowhere else has a bridge to write to.
     *
     * @param payload Ignored.
     */
    void submit(std::string_view payload) {
      (void) payload;
    }
  };

  bool available() {
    return false;
  }

  /**
   * @brief No-op WebRTC microphone placeholder on non-Windows hosts.
   */
  struct webrtc_microphone_t::impl_t {
    impl_t(signal_sender_t, std::string) {
    }

    void handle_signal(const webrtc_mic::client_signal_t &) {
    }

    void stop() {
    }

    bool active() const noexcept {
      return false;
    }
  };
}  // namespace duomic
#endif

namespace duomic {
  microphone_t::microphone_t():
      state {std::make_unique<impl_t>(std::string {})} {
  }

  microphone_t::microphone_t(std::string mapping_name):
      state {std::make_unique<impl_t>(std::move(mapping_name))} {
  }

  microphone_t::~microphone_t() = default;

  void microphone_t::submit(std::string_view packet) {
    state->submit(packet);
  }

  webrtc_microphone_t::webrtc_microphone_t(signal_sender_t signal_sender, std::string mapping_name):
      state {std::make_unique<impl_t>(std::move(signal_sender), std::move(mapping_name))} {
  }

  webrtc_microphone_t::~webrtc_microphone_t() = default;

  void webrtc_microphone_t::handle_signal(const webrtc_mic::client_signal_t &signal) {
    state->handle_signal(signal);
  }

  void webrtc_microphone_t::stop() {
    state->stop();
  }

  bool webrtc_microphone_t::active() const noexcept {
    return state->active();
  }
}  // namespace duomic
