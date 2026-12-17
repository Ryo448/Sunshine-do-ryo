/**
 * @file webrtc_mic_dll/webrtc_mic_dll.cpp
 * @brief Self-contained C-ABI wrapper around Google libwebrtc + NetEq for receive-only microphone audio.
 */

#ifndef NOMINMAX
  #define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
  #define WIN32_LEAN_AND_MEAN
#endif

#include "../src/webrtc_mic_capi.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

#include "api/audio/audio_device.h"
#include "api/audio/builtin_audio_processing_builder.h"
#include "api/audio_codecs/builtin_audio_decoder_factory.h"
#include "api/audio_codecs/builtin_audio_encoder_factory.h"
#include "api/create_modular_peer_connection_factory.h"
#include "api/enable_media.h"
#include "api/environment/environment_factory.h"
#include "api/jsep.h"
#include "api/make_ref_counted.h"
#include "api/peer_connection_interface.h"
#include "api/rtc_event_log/rtc_event_log_factory.h"
#include "api/set_local_description_observer_interface.h"
#include "api/set_remote_description_observer_interface.h"
#include "api/stats/rtc_stats_collector_callback.h"
#include "api/stats/rtcstats_objects.h"
#include "rtc_base/ssl_adapter.h"
#include "rtc_base/thread.h"
#include "rtc_base/win32_socket_init.h"

namespace {
  std::once_flag g_ssl_once;

  void ensure_ssl_init() {
    std::call_once(g_ssl_once, [] {
      webrtc::InitializeSSL();
    });
  }

  std::string json_escape(const std::string &in) {
    std::string out;
    out.reserve(in.size() + 8);
    for (unsigned char c : in) {
      switch (c) {
        case '"':
          out += "\\\"";
          break;
        case '\\':
          out += "\\\\";
          break;
        case '\b':
          out += "\\b";
          break;
        case '\f':
          out += "\\f";
          break;
        case '\n':
          out += "\\n";
          break;
        case '\r':
          out += "\\r";
          break;
        case '\t':
          out += "\\t";
          break;
        default:
          if (c < 0x20) {
            char buf[8];
            std::snprintf(buf, sizeof(buf), "\\u%04x", c);
            out += buf;
          } else {
            out += static_cast<char>(c);
          }
          break;
      }
    }
    return out;
  }

  const char *connection_state_str(webrtc::PeerConnectionInterface::PeerConnectionState st) {
    switch (st) {
      case webrtc::PeerConnectionInterface::PeerConnectionState::kNew:
        return "new";
      case webrtc::PeerConnectionInterface::PeerConnectionState::kConnecting:
        return "connecting";
      case webrtc::PeerConnectionInterface::PeerConnectionState::kConnected:
        return "connected";
      case webrtc::PeerConnectionInterface::PeerConnectionState::kDisconnected:
        return "disconnected";
      case webrtc::PeerConnectionInterface::PeerConnectionState::kFailed:
        return "failed";
      case webrtc::PeerConnectionInterface::PeerConnectionState::kClosed:
        return "closed";
    }
    return "unknown";
  }

  const char *ice_state_str(webrtc::PeerConnectionInterface::IceConnectionState st) {
    switch (st) {
      case webrtc::PeerConnectionInterface::IceConnectionState::kIceConnectionNew:
        return "new";
      case webrtc::PeerConnectionInterface::IceConnectionState::kIceConnectionChecking:
        return "checking";
      case webrtc::PeerConnectionInterface::IceConnectionState::kIceConnectionConnected:
        return "connected";
      case webrtc::PeerConnectionInterface::IceConnectionState::kIceConnectionCompleted:
        return "completed";
      case webrtc::PeerConnectionInterface::IceConnectionState::kIceConnectionFailed:
        return "failed";
      case webrtc::PeerConnectionInterface::IceConnectionState::kIceConnectionDisconnected:
        return "disconnected";
      case webrtc::PeerConnectionInterface::IceConnectionState::kIceConnectionClosed:
        return "closed";
      default:
        return "unknown";
    }
  }

  std::string icase_lower(std::string s) {
    for (char &c : s) {
      c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
  }

  std::string upsert_fmtp_param(const std::string &params, const std::string &key, const std::string &val) {
    std::vector<std::string> tokens;
    std::size_t start = 0;
    while (start <= params.size()) {
      auto semi = params.find(';', start);
      std::string tok = (semi == std::string::npos) ? params.substr(start) : params.substr(start, semi - start);
      while (!tok.empty() && tok.front() == ' ') {
        tok.erase(tok.begin());
      }
      while (!tok.empty() && tok.back() == ' ') {
        tok.pop_back();
      }
      if (!tok.empty()) {
        tokens.push_back(std::move(tok));
      }
      if (semi == std::string::npos) {
        break;
      }
      start = semi + 1;
    }

    const std::string prefix = key + "=";
    bool replaced = false;
    for (auto &t : tokens) {
      if (icase_lower(t).rfind(icase_lower(prefix), 0) == 0) {
        t = prefix + val;
        replaced = true;
      }
    }
    if (!replaced) {
      tokens.push_back(prefix + val);
    }

    std::string out;
    for (std::size_t i = 0; i < tokens.size(); ++i) {
      if (i > 0) {
        out += ';';
      }
      out += tokens[i];
    }
    return out;
  }

  std::string ensure_opus_fmtp_in_sdp(const std::string &sdp, bool enable_fec) {
    std::vector<std::string> lines;
    std::size_t pos = 0;
    while (pos < sdp.size()) {
      auto nl = sdp.find('\n', pos);
      std::string line = (nl == std::string::npos) ? sdp.substr(pos) : sdp.substr(pos, nl - pos);
      if (!line.empty() && line.back() == '\r') {
        line.pop_back();
      }
      lines.push_back(std::move(line));
      if (nl == std::string::npos) {
        break;
      }
      pos = nl + 1;
    }

    std::vector<std::string> opus_pts;
    for (const auto &l : lines) {
      if (l.rfind("a=rtpmap:", 0) == 0) {
        auto sp = l.find(' ', 9);
        if (sp != std::string::npos) {
          std::string pt = l.substr(9, sp - 9);
          std::string codec = icase_lower(l.substr(sp + 1));
          if (codec.rfind("opus/48000", 0) == 0) {
            opus_pts.push_back(pt);
          }
        }
      }
    }
    if (opus_pts.empty()) {
      return sdp;
    }

    auto patch_params = [enable_fec](std::string p) {
      p = upsert_fmtp_param(p, "minptime", "10");
      if (enable_fec) {
        p = upsert_fmtp_param(p, "useinbandfec", "1");
      }
      p = upsert_fmtp_param(p, "stereo", "0");
      p = upsert_fmtp_param(p, "sprop-stereo", "0");
      p = upsert_fmtp_param(p, "maxplaybackrate", "48000");
      return p;
    };

    for (const auto &pt : opus_pts) {
      const std::string fmtp_prefix = "a=fmtp:" + pt + " ";
      bool found = false;
      for (auto &l : lines) {
        if (l.rfind(fmtp_prefix, 0) == 0) {
          l = fmtp_prefix + patch_params(l.substr(fmtp_prefix.size()));
          found = true;
          break;
        }
      }
      if (!found) {
        const std::string rtpmap_prefix = "a=rtpmap:" + pt + " ";
        for (auto it = lines.begin(); it != lines.end(); ++it) {
          if (it->rfind(rtpmap_prefix, 0) == 0) {
            lines.insert(it + 1, fmtp_prefix + patch_params(""));
            break;
          }
        }
      }
    }

    std::string out;
    out.reserve(sdp.size() + 128);
    for (const auto &l : lines) {
      out += l;
      out += "\r\n";
    }
    return out;
  }

  /**
   * @brief Virtual receive-only AudioDeviceModule that never opens any Windows audio hardware.
   *
   * WebRTC's AudioReceiveStream feeds incoming RTP packets into NetEq, and the caller's audio thread
   * pulls 10 ms mono 48 kHz PCM frames via `Pull10ms()` -> `AudioTransport::NeedMorePlayData()`.
   */
  class ReceiveOnlyAudioDeviceModule : public webrtc::AudioDeviceModule {
   public:
    ReceiveOnlyAudioDeviceModule() = default;

    int Pull10ms(int16_t *out_pcm, int *out_samples, int *out_has_audio) {
      std::lock_guard<std::mutex> lock(transport_mutex_);
      if (!playing_.load(std::memory_order_acquire) || !audio_transport_) {
        std::memset(out_pcm, 0, SWM_FRAME_SAMPLES_10MS * sizeof(int16_t));
        if (out_samples) {
          *out_samples = SWM_FRAME_SAMPLES_10MS;
        }
        if (out_has_audio) {
          *out_has_audio = 0;
        }
        return 0;
      }

      size_t samples_out = 0;
      int64_t elapsed_ms = -1;
      int64_t ntp_ms = -1;
      const int32_t rc = audio_transport_->NeedMorePlayData(
        SWM_FRAME_SAMPLES_10MS,
        sizeof(int16_t),
        SWM_CHANNELS,
        SWM_SAMPLE_RATE,
        out_pcm,
        samples_out,
        &elapsed_ms,
        &ntp_ms
      );

      if (rc != 0 || samples_out == 0) {
        std::memset(out_pcm, 0, SWM_FRAME_SAMPLES_10MS * sizeof(int16_t));
        if (out_samples) {
          *out_samples = SWM_FRAME_SAMPLES_10MS;
        }
        if (out_has_audio) {
          *out_has_audio = 0;
        }
        return 0;
      }

      if (samples_out < SWM_FRAME_SAMPLES_10MS) {
        std::memset(out_pcm + samples_out, 0, (SWM_FRAME_SAMPLES_10MS - samples_out) * sizeof(int16_t));
      }

      bool non_zero = false;
      const size_t check_count = std::min<size_t>(samples_out, SWM_FRAME_SAMPLES_10MS);
      for (size_t i = 0; i < check_count; ++i) {
        if (out_pcm[i] != 0) {
          non_zero = true;
          break;
        }
      }

      if (out_samples) {
        *out_samples = SWM_FRAME_SAMPLES_10MS;
      }
      if (out_has_audio) {
        *out_has_audio = non_zero ? 1 : 0;
      }
      return 0;
    }

    int32_t ActiveAudioLayer(AudioLayer *audioLayer) const override {
      if (audioLayer) {
        *audioLayer = kDummyAudio;
      }
      return 0;
    }

    int32_t RegisterAudioCallback(webrtc::AudioTransport *audioCallback) override {
      std::lock_guard<std::mutex> lock(transport_mutex_);
      audio_transport_ = audioCallback;
      return 0;
    }

    int32_t Init() override {
      initialized_.store(true, std::memory_order_release);
      return 0;
    }

    int32_t Terminate() override {
      playing_.store(false, std::memory_order_release);
      std::lock_guard<std::mutex> lock(transport_mutex_);
      audio_transport_ = nullptr;
      initialized_.store(false, std::memory_order_release);
      return 0;
    }

    bool Initialized() const override {
      return initialized_.load(std::memory_order_acquire);
    }

    int16_t PlayoutDevices() override {
      return 1;
    }

    int16_t RecordingDevices() override {
      return 0;
    }

    int32_t PlayoutDeviceName(uint16_t index, char name[webrtc::kAdmMaxDeviceNameSize], char guid[webrtc::kAdmMaxGuidSize]) override {
      if (index != 0) {
        return -1;
      }
      if (name) {
        std::snprintf(name, webrtc::kAdmMaxDeviceNameSize, "Sunshine NetEq Receive-Only");
      }
      if (guid) {
        std::snprintf(guid, webrtc::kAdmMaxGuidSize, "sunshine-neteq-recvonly");
      }
      return 0;
    }

    int32_t RecordingDeviceName(uint16_t, char[webrtc::kAdmMaxDeviceNameSize], char[webrtc::kAdmMaxGuidSize]) override {
      return -1;
    }

    int32_t SetPlayoutDevice(uint16_t index) override {
      return index == 0 ? 0 : -1;
    }

    int32_t SetPlayoutDevice(WindowsDeviceType) override {
      return 0;
    }

    int32_t SetRecordingDevice(uint16_t) override {
      return -1;
    }

    int32_t SetRecordingDevice(WindowsDeviceType) override {
      return -1;
    }

    int32_t PlayoutIsAvailable(bool *available) override {
      if (available) {
        *available = true;
      }
      return 0;
    }

    int32_t InitPlayout() override {
      playout_initialized_.store(true, std::memory_order_release);
      return 0;
    }

    bool PlayoutIsInitialized() const override {
      return playout_initialized_.load(std::memory_order_acquire);
    }

    int32_t RecordingIsAvailable(bool *available) override {
      if (available) {
        *available = false;
      }
      return 0;
    }

    int32_t InitRecording() override {
      return 0;
    }

    bool RecordingIsInitialized() const override {
      return false;
    }

    int32_t StartPlayout() override {
      playing_.store(true, std::memory_order_release);
      return 0;
    }

    int32_t StopPlayout() override {
      playing_.store(false, std::memory_order_release);
      return 0;
    }

    bool Playing() const override {
      return playing_.load(std::memory_order_acquire);
    }

    int32_t StartRecording() override {
      return 0;
    }

    int32_t StopRecording() override {
      return 0;
    }

    bool Recording() const override {
      return false;
    }

    int32_t InitSpeaker() override {
      return 0;
    }

    bool SpeakerIsInitialized() const override {
      return true;
    }

    int32_t InitMicrophone() override {
      return -1;
    }

    bool MicrophoneIsInitialized() const override {
      return false;
    }

    int32_t SpeakerVolumeIsAvailable(bool *available) override {
      if (available) {
        *available = false;
      }
      return 0;
    }

    int32_t SetSpeakerVolume(uint32_t) override {
      return -1;
    }

    int32_t SpeakerVolume(uint32_t *) const override {
      return -1;
    }

    int32_t MaxSpeakerVolume(uint32_t *) const override {
      return -1;
    }

    int32_t MinSpeakerVolume(uint32_t *) const override {
      return -1;
    }

    int32_t MicrophoneVolumeIsAvailable(bool *available) override {
      if (available) {
        *available = false;
      }
      return 0;
    }

    int32_t SetMicrophoneVolume(uint32_t) override {
      return -1;
    }

    int32_t MicrophoneVolume(uint32_t *) const override {
      return -1;
    }

    int32_t MaxMicrophoneVolume(uint32_t *) const override {
      return -1;
    }

    int32_t MinMicrophoneVolume(uint32_t *) const override {
      return -1;
    }

    int32_t SpeakerMuteIsAvailable(bool *available) override {
      if (available) {
        *available = false;
      }
      return 0;
    }

    int32_t SetSpeakerMute(bool) override {
      return -1;
    }

    int32_t SpeakerMute(bool *) const override {
      return -1;
    }

    int32_t MicrophoneMuteIsAvailable(bool *available) override {
      if (available) {
        *available = false;
      }
      return 0;
    }

    int32_t SetMicrophoneMute(bool) override {
      return -1;
    }

    int32_t MicrophoneMute(bool *) const override {
      return -1;
    }

    int32_t StereoPlayoutIsAvailable(bool *available) const override {
      if (available) {
        *available = false;
      }
      return 0;
    }

    int32_t SetStereoPlayout(bool enable) override {
      return enable ? -1 : 0;
    }

    int32_t StereoPlayout(bool *enabled) const override {
      if (enabled) {
        *enabled = false;
      }
      return 0;
    }

    int32_t StereoRecordingIsAvailable(bool *available) const override {
      if (available) {
        *available = false;
      }
      return 0;
    }

    int32_t SetStereoRecording(bool) override {
      return -1;
    }

    int32_t StereoRecording(bool *enabled) const override {
      if (enabled) {
        *enabled = false;
      }
      return 0;
    }

    int32_t PlayoutDelay(uint16_t *delayMS) const override {
      if (delayMS) {
        *delayMS = 10;
      }
      return 0;
    }

    bool BuiltInAECIsAvailable() const override {
      return false;
    }

    bool BuiltInAGCIsAvailable() const override {
      return false;
    }

    bool BuiltInNSIsAvailable() const override {
      return false;
    }

    int32_t EnableBuiltInAEC(bool) override {
      return -1;
    }

    int32_t EnableBuiltInAGC(bool) override {
      return -1;
    }

    int32_t EnableBuiltInNS(bool) override {
      return -1;
    }

   protected:
    ~ReceiveOnlyAudioDeviceModule() override = default;

   private:
    std::mutex transport_mutex_;
    webrtc::AudioTransport *audio_transport_ = nullptr;
    std::atomic<bool> initialized_{false};
    std::atomic<bool> playout_initialized_{false};
    std::atomic<bool> playing_{false};
  };

  class SetRemoteDescObserver : public webrtc::SetRemoteDescriptionObserverInterface {
   public:
    explicit SetRemoteDescObserver(std::promise<std::string> p):
        promise_(std::move(p)) {
    }

    void OnSetRemoteDescriptionComplete(webrtc::RTCError error) override {
      if (error.ok()) {
        promise_.set_value("");
      } else {
        promise_.set_value(error.message() ? std::string(error.message()) : "SetRemoteDescription failed");
      }
    }

   private:
    std::promise<std::string> promise_;
  };

  class SetLocalDescObserver : public webrtc::SetLocalDescriptionObserverInterface {
   public:
    explicit SetLocalDescObserver(std::promise<std::string> p):
        promise_(std::move(p)) {
    }

    void OnSetLocalDescriptionComplete(webrtc::RTCError error) override {
      if (error.ok()) {
        promise_.set_value("");
      } else {
        promise_.set_value(error.message() ? std::string(error.message()) : "SetLocalDescription failed");
      }
    }

   private:
    std::promise<std::string> promise_;
  };

  class CreateAnswerObserver : public webrtc::CreateSessionDescriptionObserver {
   public:
    explicit CreateAnswerObserver(std::promise<std::pair<std::string, std::string>> p):
        promise_(std::move(p)) {
    }

    void OnSuccess(webrtc::SessionDescriptionInterface *desc) override {
      std::string sdp;
      if (desc && desc->ToString(&sdp)) {
        promise_.set_value({std::move(sdp), ""});
      } else {
        promise_.set_value({"", "Failed to serialize answer SDP"});
      }
      delete desc;
    }

    void OnFailure(webrtc::RTCError error) override {
      promise_.set_value({"", error.message() ? std::string(error.message()) : "CreateAnswer failed"});
    }

   private:
    std::promise<std::pair<std::string, std::string>> promise_;
  };

  class StatsCollector : public webrtc::RTCStatsCollectorCallback {
   public:
    explicit StatsCollector(std::promise<webrtc::scoped_refptr<const webrtc::RTCStatsReport>> p):
        promise_(std::move(p)) {
    }

    void OnStatsDelivered(const webrtc::scoped_refptr<const webrtc::RTCStatsReport> &report) override {
      promise_.set_value(report);
    }

   private:
    std::promise<webrtc::scoped_refptr<const webrtc::RTCStatsReport>> promise_;
  };
}  // namespace

struct swm_session_t final : public webrtc::PeerConnectionObserver {
  swm_config_t config{};
  swm_callbacks_t callbacks{};
  void *user_ctx = nullptr;
  std::atomic<bool> destroying{false};
  std::atomic<webrtc::PeerConnectionInterface::PeerConnectionState> pc_state{
    webrtc::PeerConnectionInterface::PeerConnectionState::kNew};
  std::atomic<webrtc::PeerConnectionInterface::IceConnectionState> ice_state{
    webrtc::PeerConnectionInterface::IceConnectionState::kIceConnectionNew};

  std::unique_ptr<webrtc::WinsockInitializer> winsock;
  std::unique_ptr<webrtc::Thread> network_thread;
  std::unique_ptr<webrtc::Thread> worker_thread;
  std::unique_ptr<webrtc::Thread> signaling_thread;
  webrtc::scoped_refptr<ReceiveOnlyAudioDeviceModule> adm;
  webrtc::scoped_refptr<webrtc::PeerConnectionFactoryInterface> factory;
  webrtc::scoped_refptr<webrtc::PeerConnectionInterface> pc;

  void OnSignalingChange(webrtc::PeerConnectionInterface::SignalingState) override {}
  void OnDataChannel(webrtc::scoped_refptr<webrtc::DataChannelInterface>) override {}
  void OnIceGatheringChange(webrtc::PeerConnectionInterface::IceGatheringState) override {}

  void OnStandardizedIceConnectionChange(webrtc::PeerConnectionInterface::IceConnectionState new_state) override {
    ice_state.store(new_state, std::memory_order_release);
    if (!destroying.load(std::memory_order_acquire) && callbacks.on_state_change) {
      callbacks.on_state_change(user_ctx, ice_state_str(new_state), "ice");
    }
  }

  void OnConnectionChange(webrtc::PeerConnectionInterface::PeerConnectionState new_state) override {
    pc_state.store(new_state, std::memory_order_release);
    if (!destroying.load(std::memory_order_acquire) && callbacks.on_state_change) {
      callbacks.on_state_change(user_ctx, connection_state_str(new_state), "connection");
    }
  }

  void OnIceCandidate(const webrtc::IceCandidate *candidate) override {
    if (destroying.load(std::memory_order_acquire) || !candidate || !callbacks.on_ice_candidate) {
      return;
    }
    std::string sdp;
    if (!candidate->ToString(&sdp)) {
      return;
    }
    const std::string mid = candidate->sdp_mid();
    callbacks.on_ice_candidate(user_ctx, mid.c_str(), candidate->sdp_mline_index(), sdp.c_str());
  }
};

extern "C" {

int swm_abi_version(void) {
  return SWM_ABI_VERSION;
}

swm_session_t *swm_session_create(const swm_config_t *cfg, const swm_callbacks_t *cbs, void *user_ctx) {
  if (!cbs || cbs->struct_size < sizeof(swm_callbacks_t)) {
    return nullptr;
  }
  if (cfg && cfg->struct_size < sizeof(swm_config_t)) {
    return nullptr;
  }

  ensure_ssl_init();

  auto session = std::make_unique<swm_session_t>();
  if (cfg) {
    session->config = *cfg;
  } else {
    session->config.struct_size = sizeof(swm_config_t);
    session->config.jitter_buffer_min_delay_ms = 0;
    session->config.enable_opus_fec = 1;
  }
  session->callbacks = *cbs;
  session->user_ctx = user_ctx;
  session->winsock = std::make_unique<webrtc::WinsockInitializer>();

  session->network_thread = webrtc::Thread::CreateWithSocketServer();
  session->worker_thread = webrtc::Thread::Create();
  session->signaling_thread = webrtc::Thread::Create();
  if (!session->network_thread || !session->worker_thread || !session->signaling_thread ||
      !session->network_thread->Start() || !session->worker_thread->Start() || !session->signaling_thread->Start()) {
    return nullptr;
  }

  session->adm = webrtc::make_ref_counted<ReceiveOnlyAudioDeviceModule>();

  webrtc::PeerConnectionFactoryDependencies deps;
  deps.network_thread = session->network_thread.get();
  deps.worker_thread = session->worker_thread.get();
  deps.signaling_thread = session->signaling_thread.get();
  deps.env = webrtc::CreateEnvironment();
  deps.adm = session->adm;
  deps.audio_encoder_factory = webrtc::CreateBuiltinAudioEncoderFactory();
  deps.audio_decoder_factory = webrtc::CreateBuiltinAudioDecoderFactory();
  deps.event_log_factory = std::make_unique<webrtc::RtcEventLogFactory>();
  deps.audio_processing_builder = std::make_unique<webrtc::BuiltinAudioProcessingBuilder>();
  webrtc::EnableMedia(deps);

  session->factory = webrtc::CreateModularPeerConnectionFactory(std::move(deps));
  if (!session->factory) {
    return nullptr;
  }

  webrtc::PeerConnectionInterface::RTCConfiguration rtc_cfg;
  rtc_cfg.sdp_semantics = webrtc::SdpSemantics::kUnifiedPlan;
  rtc_cfg.bundle_policy = webrtc::PeerConnectionInterface::kBundlePolicyMaxBundle;
  rtc_cfg.rtcp_mux_policy = webrtc::PeerConnectionInterface::kRtcpMuxPolicyRequire;
  rtc_cfg.enable_implicit_rollback = true;

  webrtc::PeerConnectionDependencies pc_deps(session.get());
  auto pc_or = session->factory->CreatePeerConnectionOrError(rtc_cfg, std::move(pc_deps));
  if (!pc_or.ok()) {
    return nullptr;
  }
  session->pc = pc_or.MoveValue();
  return session.release();
}

void swm_session_destroy(swm_session_t *session) {
  if (!session) {
    return;
  }
  session->destroying.store(true, std::memory_order_release);
  if (session->pc) {
    session->pc->Close();
    session->pc = nullptr;
  }
  session->factory = nullptr;
  if (session->adm) {
    session->adm->Terminate();
    session->adm = nullptr;
  }
  if (session->signaling_thread) {
    session->signaling_thread->Stop();
    session->signaling_thread.reset();
  }
  if (session->worker_thread) {
    session->worker_thread->Stop();
    session->worker_thread.reset();
  }
  if (session->network_thread) {
    session->network_thread->Stop();
    session->network_thread.reset();
  }
  delete session;
}

int swm_session_set_remote_offer(swm_session_t *session, const char *offer_sdp) {
  if (!session || !session->pc || !offer_sdp || session->destroying.load(std::memory_order_acquire)) {
    return -1;
  }

  webrtc::SdpParseError err;
  auto offer = webrtc::CreateSessionDescription(webrtc::SdpType::kOffer, offer_sdp, &err);
  if (!offer) {
    return -2;
  }

  std::promise<std::string> set_remote_promise;
  auto set_remote_future = set_remote_promise.get_future();
  session->pc->SetRemoteDescription(
    std::move(offer),
    webrtc::make_ref_counted<SetRemoteDescObserver>(std::move(set_remote_promise))
  );
  if (set_remote_future.wait_for(std::chrono::seconds(5)) != std::future_status::ready ||
      !set_remote_future.get().empty()) {
    return -3;
  }

  // Enforce recvonly direction and Opus preference on audio transceiver.
  const auto recv_caps = session->factory->GetRtpReceiverCapabilities(webrtc::MediaType::AUDIO);
  std::vector<webrtc::RtpCodecCapability> opus_first;
  for (const auto &c : recv_caps.codecs) {
    if (icase_lower(c.name) == "opus") {
      opus_first.push_back(c);
    }
  }
  for (const auto &c : recv_caps.codecs) {
    if (icase_lower(c.name) != "opus") {
      opus_first.push_back(c);
    }
  }

  for (const auto &t : session->pc->GetTransceivers()) {
    if (t && t->media_type() == webrtc::MediaType::AUDIO) {
      t->SetDirectionWithError(webrtc::RtpTransceiverDirection::kRecvOnly);
      if (!opus_first.empty()) {
        t->SetCodecPreferences(opus_first);
      }
      if (session->config.jitter_buffer_min_delay_ms > 0) {
        if (auto r = t->receiver()) {
          r->SetJitterBufferMinimumDelay(session->config.jitter_buffer_min_delay_ms / 1000.0);
        }
      }
    }
  }

  std::promise<std::pair<std::string, std::string>> create_answer_promise;
  auto create_answer_future = create_answer_promise.get_future();
  auto answer_obs = webrtc::make_ref_counted<CreateAnswerObserver>(std::move(create_answer_promise));
  webrtc::PeerConnectionInterface::RTCOfferAnswerOptions opts;
  session->pc->CreateAnswer(answer_obs.get(), opts);
  if (create_answer_future.wait_for(std::chrono::seconds(5)) != std::future_status::ready) {
    return -4;
  }
  auto [answer_sdp, answer_err] = create_answer_future.get();
  if (answer_sdp.empty() || !answer_err.empty()) {
    return -5;
  }

  const std::string patched_answer = ensure_opus_fmtp_in_sdp(answer_sdp, session->config.enable_opus_fec != 0);
  auto local_desc = webrtc::CreateSessionDescription(webrtc::SdpType::kAnswer, patched_answer, &err);
  if (!local_desc) {
    return -6;
  }

  std::promise<std::string> set_local_promise;
  auto set_local_future = set_local_promise.get_future();
  session->pc->SetLocalDescription(
    std::move(local_desc),
    webrtc::make_ref_counted<SetLocalDescObserver>(std::move(set_local_promise))
  );
  if (set_local_future.wait_for(std::chrono::seconds(5)) != std::future_status::ready ||
      !set_local_future.get().empty()) {
    return -7;
  }

  if (!session->destroying.load(std::memory_order_acquire) && session->callbacks.on_local_answer) {
    session->callbacks.on_local_answer(session->user_ctx, patched_answer.c_str());
  }
  return 0;
}

int swm_session_add_ice_candidate(swm_session_t *session, const char *mid, int mline, const char *candidate) {
  if (!session || !session->pc || !candidate || session->destroying.load(std::memory_order_acquire)) {
    return -1;
  }
  webrtc::SdpParseError err;
  std::unique_ptr<webrtc::IceCandidate> cand(
    webrtc::CreateIceCandidate(mid ? mid : "", mline, candidate, &err)
  );
  if (!cand) {
    return -2;
  }
  return session->pc->AddIceCandidate(cand.get()) ? 0 : -3;
}

int swm_session_pull_pcm_10ms(
  swm_session_t *session,
  int16_t *out_pcm,
  size_t max_samples,
  int *out_samples,
  int *out_has_audio
) {
  if (!session || !session->adm || !out_pcm || max_samples < SWM_FRAME_SAMPLES_10MS) {
    return -1;
  }
  return session->adm->Pull10ms(out_pcm, out_samples, out_has_audio);
}

int swm_session_get_stats_json(swm_session_t *session, char *out_buf, size_t out_cap) {
  if (!session || !session->pc || !out_buf || out_cap < 2) {
    return -1;
  }

  std::promise<webrtc::scoped_refptr<const webrtc::RTCStatsReport>> stats_promise;
  auto stats_future = stats_promise.get_future();
  auto collector = webrtc::make_ref_counted<StatsCollector>(std::move(stats_promise));
  session->pc->GetStats(collector.get());

  webrtc::scoped_refptr<const webrtc::RTCStatsReport> report;
  if (stats_future.wait_for(std::chrono::milliseconds(1000)) == std::future_status::ready) {
    report = stats_future.get();
  }

  uint32_t packets_received = 0;
  int32_t packets_lost = 0;
  uint64_t bytes_received = 0;
  double jitter = 0.0;
  double jb_delay = 0.0;
  double jb_min_delay = 0.0;
  uint64_t jb_emitted = 0;
  uint64_t concealed = 0;
  uint64_t silent_concealed = 0;
  uint64_t concealment_events = 0;
  uint64_t inserted_decel = 0;
  uint64_t removed_accel = 0;
  uint64_t fec_received = 0;
  uint64_t fec_discarded = 0;
  uint64_t total_samples = 0;
  double total_duration = 0.0;
  double audio_level = 0.0;
  double rtt = -1.0;
  std::string transport_ice_state = ice_state_str(session->ice_state.load(std::memory_order_acquire));
  std::string dtls_state;

  if (report) {
    for (const auto &stat : *report) {
      if (std::strcmp(stat.type(), webrtc::RTCInboundRtpStreamStats::kType) == 0) {
        const auto &in = stat.cast_to<webrtc::RTCInboundRtpStreamStats>();
        if (in.kind.value_or("") == "audio") {
          packets_received = in.packets_received.value_or(0);
          packets_lost = in.packets_lost.value_or(0);
          bytes_received = in.bytes_received.value_or(0);
          jitter = in.jitter.value_or(0.0);
          jb_delay = in.jitter_buffer_delay.value_or(0.0);
          jb_min_delay = in.jitter_buffer_minimum_delay.value_or(0.0);
          jb_emitted = in.jitter_buffer_emitted_count.value_or(0);
          concealed = in.concealed_samples.value_or(0);
          silent_concealed = in.silent_concealed_samples.value_or(0);
          concealment_events = in.concealment_events.value_or(0);
          inserted_decel = in.inserted_samples_for_deceleration.value_or(0);
          removed_accel = in.removed_samples_for_acceleration.value_or(0);
          fec_received = in.fec_packets_received.value_or(0);
          fec_discarded = in.fec_packets_discarded.value_or(0);
          total_samples = in.total_samples_received.value_or(0);
          total_duration = in.total_samples_duration.value_or(0.0);
          audio_level = in.audio_level.value_or(0.0);
        }
      } else if (std::strcmp(stat.type(), webrtc::RTCIceCandidatePairStats::kType) == 0) {
        const auto &pair = stat.cast_to<webrtc::RTCIceCandidatePairStats>();
        if (pair.nominated.value_or(false) || pair.state.value_or("") == "succeeded") {
          if (pair.current_round_trip_time.has_value()) {
            rtt = *pair.current_round_trip_time;
          }
        }
      } else if (std::strcmp(stat.type(), webrtc::RTCTransportStats::kType) == 0) {
        const auto &tr = stat.cast_to<webrtc::RTCTransportStats>();
        if (tr.ice_state.has_value()) {
          transport_ice_state = *tr.ice_state;
        }
        if (tr.dtls_state.has_value()) {
          dtls_state = *tr.dtls_state;
        }
      }
    }
  }

  const double avg_jb_ms = jb_emitted > 0 ? (jb_delay / static_cast<double>(jb_emitted)) * 1000.0 : 0.0;
  std::ostringstream oss;
  oss << "{"
      << "\"connectionState\":\"" << json_escape(connection_state_str(session->pc_state.load(std::memory_order_acquire))) << "\","
      << "\"iceState\":\"" << json_escape(transport_ice_state) << "\","
      << "\"dtlsState\":\"" << json_escape(dtls_state) << "\","
      << "\"packetsReceived\":" << packets_received << ","
      << "\"packetsLost\":" << packets_lost << ","
      << "\"bytesReceived\":" << bytes_received << ","
      << "\"jitterSec\":" << jitter << ","
      << "\"jitterBufferDelaySec\":" << jb_delay << ","
      << "\"jitterBufferMinimumDelaySec\":" << jb_min_delay << ","
      << "\"jitterBufferEmittedCount\":" << jb_emitted << ","
      << "\"jitterBufferAvgMs\":" << avg_jb_ms << ","
      << "\"concealedSamples\":" << concealed << ","
      << "\"silentConcealedSamples\":" << silent_concealed << ","
      << "\"concealmentEvents\":" << concealment_events << ","
      << "\"insertedSamplesForDeceleration\":" << inserted_decel << ","
      << "\"removedSamplesForAcceleration\":" << removed_accel << ","
      << "\"fecPacketsReceived\":" << fec_received << ","
      << "\"fecPacketsDiscarded\":" << fec_discarded << ","
      << "\"totalSamplesReceived\":" << total_samples << ","
      << "\"totalSamplesDurationSec\":" << total_duration << ","
      << "\"audioLevel\":" << audio_level << ","
      << "\"currentRoundTripTimeSec\":" << rtt
      << "}";

  const std::string json = oss.str();
  if (json.size() + 1 > out_cap) {
    return -2;
  }
  std::memcpy(out_buf, json.data(), json.size() + 1);
  return static_cast<int>(json.size());
}

}  // extern "C"
