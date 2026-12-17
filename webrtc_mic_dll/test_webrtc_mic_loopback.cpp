/**
 * @file webrtc_mic_dll/test_webrtc_mic_loopback.cpp
 * @brief End-to-end loopback test exercising Google libwebrtc + NetEq under clean and impaired networks.
 */

#ifndef NOMINMAX
  #define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
  #define WIN32_LEAN_AND_MEAN
#endif

#include "../src/webrtc_mic_capi.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <timeapi.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <future>
#include <memory>
#include <mutex>
#include <queue>
#include <random>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "api/audio/audio_device.h"
#include "api/audio/builtin_audio_processing_builder.h"
#include "api/audio_codecs/builtin_audio_decoder_factory.h"
#include "api/audio_codecs/builtin_audio_encoder_factory.h"
#include "api/audio_options.h"
#include "api/create_modular_peer_connection_factory.h"
#include "api/enable_media.h"
#include "api/environment/environment_factory.h"
#include "api/jsep.h"
#include "api/make_ref_counted.h"
#include "api/media_stream_interface.h"
#include "api/peer_connection_interface.h"
#include "api/rtc_event_log/rtc_event_log_factory.h"
#include "api/rtp_transceiver_interface.h"
#include "api/set_local_description_observer_interface.h"
#include "api/set_remote_description_observer_interface.h"
#include "rtc_base/ssl_adapter.h"
#include "rtc_base/thread.h"
#include "rtc_base/win32_socket_init.h"

namespace {
  struct ProxyConfig {
    std::atomic<double> loss_prob{0.0};
    std::atomic<int> burst_len{0};
    std::atomic<double> burst_prob{0.0};
    std::atomic<double> reorder_prob{0.0};
    std::atomic<int> jitter_max_ms{0};
    std::atomic<int> spike_ms{0};
    std::atomic<double> spike_prob{0.0};
  };

  bool is_rtp_media_packet(const uint8_t *buf, int len) {
    if (len < 12) {
      return false;
    }
    // RFC 7983 demux: RTP/RTCP has first byte in [128, 191].
    if (buf[0] < 128 || buf[0] > 191) {
      return false;
    }
    // RTCP payload types are 200..211 (with marker bit 72..83 -> byte[1] in 192..223).
    const uint8_t pt = buf[1] & 0x7F;
    if (pt >= 64 && pt <= 95) {
      return false;
    }
    return true;
  }

  class UdpImpairmentProxy {
   public:
    explicit UdpImpairmentProxy(ProxyConfig &cfg):
        cfg_(cfg) {
      sock_sender_side_ = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
      sock_recv_side_ = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);

      auto bind_any = [](SOCKET s) -> uint16_t {
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
        addr.sin_port = 0;
        if (bind(s, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0) {
          return 0;
        }
        int alen = sizeof(addr);
        getsockname(s, reinterpret_cast<sockaddr *>(&addr), &alen);
        u_long nb = 1;
        ioctlsocket(s, FIONBIO, &nb);
        return ntohs(addr.sin_port);
      };

      port_for_sender_ = bind_any(sock_sender_side_);
      port_for_recv_ = bind_any(sock_recv_side_);

      worker_ = std::thread([this] { run(); });
    }

    ~UdpImpairmentProxy() {
      stop_.store(true, std::memory_order_release);
      if (worker_.joinable()) {
        worker_.join();
      }
      if (sock_sender_side_ != INVALID_SOCKET) {
        closesocket(sock_sender_side_);
      }
      if (sock_recv_side_ != INVALID_SOCKET) {
        closesocket(sock_recv_side_);
      }
    }

    uint16_t port_for_sender() const { return port_for_sender_; }
    uint16_t port_for_recv() const { return port_for_recv_; }

    void set_real_sender_addr(const sockaddr_in &a) {
      std::lock_guard<std::mutex> lk(addr_mtx_);
      real_sender_ = a;
      has_sender_ = true;
    }

    void set_real_recv_addr(const sockaddr_in &a) {
      std::lock_guard<std::mutex> lk(addr_mtx_);
      real_recv_ = a;
      has_recv_ = true;
    }

   private:
    struct ScheduledPacket {
      std::chrono::steady_clock::time_point send_at;
      uint64_t seq;
      std::vector<uint8_t> data;
      bool operator>(const ScheduledPacket &o) const {
        if (send_at != o.send_at) {
          return send_at > o.send_at;
        }
        return seq > o.seq;
      }
    };

    void run() {
      std::mt19937 rng(12345);
      std::uniform_real_distribution<double> u01(0.0, 1.0);
      std::priority_queue<ScheduledPacket, std::vector<ScheduledPacket>, std::greater<ScheduledPacket>> pq;
      uint64_t seq_gen = 0;
      int burst_drop_rem = 0;
      std::vector<uint8_t> held_for_reorder;

      uint8_t buf[4096];
      while (!stop_.load(std::memory_order_acquire)) {
        // Sender -> Receiver (on sock_sender_side_)
        sockaddr_in from{};
        int flen = sizeof(from);
        int n = recvfrom(sock_sender_side_, reinterpret_cast<char *>(buf), sizeof(buf), 0,
                         reinterpret_cast<sockaddr *>(&from), &flen);
        if (n > 0) {
          {
            std::lock_guard<std::mutex> lk(addr_mtx_);
            real_sender_ = from;
            has_sender_ = true;
          }
          if (is_rtp_media_packet(buf, n)) {
            bool drop = false;
            if (burst_drop_rem > 0) {
              drop = true;
              --burst_drop_rem;
            } else if (cfg_.burst_len.load() > 0 && u01(rng) < cfg_.burst_prob.load()) {
              drop = true;
              burst_drop_rem = cfg_.burst_len.load() - 1;
            } else if (u01(rng) < cfg_.loss_prob.load()) {
              drop = true;
            }

            if (!drop) {
              const int jmax = cfg_.jitter_max_ms.load();
              int delay_ms = jmax > 0 ? static_cast<int>(u01(rng) * jmax) : 0;
              if (cfg_.spike_ms.load() > 0 && u01(rng) < cfg_.spike_prob.load()) {
                delay_ms += cfg_.spike_ms.load();
              }
              if (u01(rng) < cfg_.reorder_prob.load() && held_for_reorder.empty()) {
                held_for_reorder.assign(buf, buf + n);
              } else {
                pq.push({std::chrono::steady_clock::now() + std::chrono::milliseconds(delay_ms),
                         seq_gen++, std::vector<uint8_t>(buf, buf + n)});
                if (!held_for_reorder.empty()) {
                  pq.push({std::chrono::steady_clock::now() + std::chrono::milliseconds(delay_ms),
                           seq_gen++, std::move(held_for_reorder)});
                  held_for_reorder.clear();
                }
              }
            }
          } else {
            // Forward STUN/DTLS/RTCP immediately without impairment.
            std::lock_guard<std::mutex> lk(addr_mtx_);
            if (has_recv_) {
              sendto(sock_recv_side_, reinterpret_cast<const char *>(buf), n, 0,
                     reinterpret_cast<const sockaddr *>(&real_recv_), sizeof(real_recv_));
            }
          }
        }

        // Receiver -> Sender (on sock_recv_side_)
        flen = sizeof(from);
        n = recvfrom(sock_recv_side_, reinterpret_cast<char *>(buf), sizeof(buf), 0,
                     reinterpret_cast<sockaddr *>(&from), &flen);
        if (n > 0) {
          std::lock_guard<std::mutex> lk(addr_mtx_);
          real_recv_ = from;
          has_recv_ = true;
          if (has_sender_) {
            sendto(sock_sender_side_, reinterpret_cast<const char *>(buf), n, 0,
                   reinterpret_cast<const sockaddr *>(&real_sender_), sizeof(real_sender_));
          }
        }

        // Drain due impaired packets.
        const auto now = std::chrono::steady_clock::now();
        while (!pq.empty() && pq.top().send_at <= now) {
          auto pkt = std::move(const_cast<ScheduledPacket &>(pq.top()));
          pq.pop();
          std::lock_guard<std::mutex> lk(addr_mtx_);
          if (has_recv_) {
            sendto(sock_recv_side_, reinterpret_cast<const char *>(pkt.data.data()),
                   static_cast<int>(pkt.data.size()), 0,
                   reinterpret_cast<const sockaddr *>(&real_recv_), sizeof(real_recv_));
          }
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
    }

    ProxyConfig &cfg_;
    SOCKET sock_sender_side_ = INVALID_SOCKET;
    SOCKET sock_recv_side_ = INVALID_SOCKET;
    uint16_t port_for_sender_ = 0;
    uint16_t port_for_recv_ = 0;
    std::mutex addr_mtx_;
    sockaddr_in real_sender_{};
    sockaddr_in real_recv_{};
    bool has_sender_ = false;
    bool has_recv_ = false;
    std::atomic<bool> stop_{false};
    std::thread worker_;
  };

  // Synthetic send-only ADM feeding a clean sine wave (or silence when muted) every 10 ms.
  class TestSendAudioDeviceModule : public webrtc::AudioDeviceModule {
   public:
    explicit TestSendAudioDeviceModule(double freq_hz):
        freq_hz_(freq_hz) {
    }

    void set_muted(bool m) { muted_.store(m, std::memory_order_release); }
    void set_freq(double f) { freq_hz_.store(f, std::memory_order_release); }

    int32_t ActiveAudioLayer(AudioLayer *audioLayer) const override {
      if (audioLayer) *audioLayer = kDummyAudio;
      return 0;
    }
    int32_t RegisterAudioCallback(webrtc::AudioTransport *cb) override {
      std::lock_guard<std::mutex> lk(mtx_);
      transport_ = cb;
      return 0;
    }
    int32_t Init() override { initialized_ = true; return 0; }
    int32_t Terminate() override {
      StopRecording();
      std::lock_guard<std::mutex> lk(mtx_);
      transport_ = nullptr;
      initialized_ = false;
      return 0;
    }
    bool Initialized() const override { return initialized_; }
    int16_t PlayoutDevices() override { return 0; }
    int16_t RecordingDevices() override { return 1; }
    int32_t PlayoutDeviceName(uint16_t, char[webrtc::kAdmMaxDeviceNameSize], char[webrtc::kAdmMaxGuidSize]) override { return -1; }
    int32_t RecordingDeviceName(uint16_t i, char n[webrtc::kAdmMaxDeviceNameSize], char g[webrtc::kAdmMaxGuidSize]) override {
      if (i != 0) return -1;
      if (n) std::snprintf(n, webrtc::kAdmMaxDeviceNameSize, "Synthetic Tone Mic");
      if (g) std::snprintf(g, webrtc::kAdmMaxGuidSize, "synth-mic");
      return 0;
    }
    int32_t SetPlayoutDevice(uint16_t) override { return -1; }
    int32_t SetPlayoutDevice(WindowsDeviceType) override { return -1; }
    int32_t SetRecordingDevice(uint16_t i) override { return i == 0 ? 0 : -1; }
    int32_t SetRecordingDevice(WindowsDeviceType) override { return 0; }
    int32_t PlayoutIsAvailable(bool *a) override { if (a) *a = false; return 0; }
    int32_t InitPlayout() override { return -1; }
    bool PlayoutIsInitialized() const override { return false; }
    int32_t RecordingIsAvailable(bool *a) override { if (a) *a = true; return 0; }
    int32_t InitRecording() override { rec_init_ = true; return 0; }
    bool RecordingIsInitialized() const override { return rec_init_; }
    int32_t StartPlayout() override { return -1; }
    int32_t StopPlayout() override { return 0; }
    bool Playing() const override { return false; }
    int32_t StartRecording() override {
      if (recording_.exchange(true)) return 0;
      rec_thread_ = std::thread([this] { capture_loop(); });
      return 0;
    }
    int32_t StopRecording() override {
      if (!recording_.exchange(false)) return 0;
      if (rec_thread_.joinable()) rec_thread_.join();
      return 0;
    }
    bool Recording() const override { return recording_; }
    int32_t InitSpeaker() override { return -1; }
    bool SpeakerIsInitialized() const override { return false; }
    int32_t InitMicrophone() override { return 0; }
    bool MicrophoneIsInitialized() const override { return true; }
    int32_t SpeakerVolumeIsAvailable(bool *a) override { if (a) *a = false; return 0; }
    int32_t SetSpeakerVolume(uint32_t) override { return -1; }
    int32_t SpeakerVolume(uint32_t *) const override { return -1; }
    int32_t MaxSpeakerVolume(uint32_t *) const override { return -1; }
    int32_t MinSpeakerVolume(uint32_t *) const override { return -1; }
    int32_t MicrophoneVolumeIsAvailable(bool *a) override { if (a) *a = false; return 0; }
    int32_t SetMicrophoneVolume(uint32_t) override { return -1; }
    int32_t MicrophoneVolume(uint32_t *) const override { return -1; }
    int32_t MaxMicrophoneVolume(uint32_t *) const override { return -1; }
    int32_t MinMicrophoneVolume(uint32_t *) const override { return -1; }
    int32_t SpeakerMuteIsAvailable(bool *a) override { if (a) *a = false; return 0; }
    int32_t SetSpeakerMute(bool) override { return -1; }
    int32_t SpeakerMute(bool *) const override { return -1; }
    int32_t MicrophoneMuteIsAvailable(bool *a) override { if (a) *a = false; return 0; }
    int32_t SetMicrophoneMute(bool m) override { muted_.store(m); return 0; }
    int32_t MicrophoneMute(bool *m) const override { if (m) *m = muted_.load(); return 0; }
    int32_t StereoPlayoutIsAvailable(bool *a) const override { if (a) *a = false; return 0; }
    int32_t SetStereoPlayout(bool) override { return -1; }
    int32_t StereoPlayout(bool *e) const override { if (e) *e = false; return 0; }
    int32_t StereoRecordingIsAvailable(bool *a) const override { if (a) *a = false; return 0; }
    int32_t SetStereoRecording(bool e) override { return e ? -1 : 0; }
    int32_t StereoRecording(bool *e) const override { if (e) *e = false; return 0; }
    int32_t PlayoutDelay(uint16_t *d) const override { if (d) *d = 0; return 0; }
    bool BuiltInAECIsAvailable() const override { return false; }
    bool BuiltInAGCIsAvailable() const override { return false; }
    bool BuiltInNSIsAvailable() const override { return false; }
    int32_t EnableBuiltInAEC(bool) override { return -1; }
    int32_t EnableBuiltInAGC(bool) override { return -1; }
    int32_t EnableBuiltInNS(bool) override { return -1; }

   protected:
    ~TestSendAudioDeviceModule() override { StopRecording(); }

   private:
    void capture_loop() {
      double phase = 0.0;
      constexpr double two_pi = 6.28318530717958647692;
      auto next_tick = std::chrono::steady_clock::now();
      int16_t pcm[480];
      while (recording_.load(std::memory_order_acquire)) {
        next_tick += std::chrono::milliseconds(10);
        const bool m = muted_.load(std::memory_order_acquire);
        const double f = freq_hz_.load(std::memory_order_acquire);
        const double dphi = two_pi * f / 48000.0;
        for (int i = 0; i < 480; ++i) {
          pcm[i] = m ? 0 : static_cast<int16_t>(std::lround(16384.0 * std::sin(phase)));
          phase += dphi;
          if (phase > two_pi) phase -= two_pi;
        }
        {
          std::lock_guard<std::mutex> lk(mtx_);
          if (transport_) {
            uint32_t new_mic_level = 0;
            transport_->RecordedDataIsAvailable(pcm, 480, 2, 1, 48000, 0, 0, 0, false, new_mic_level);
          }
        }
        std::this_thread::sleep_until(next_tick);
      }
    }

    std::atomic<double> freq_hz_;
    std::atomic<bool> muted_{false};
    std::atomic<bool> initialized_{false};
    std::atomic<bool> rec_init_{false};
    std::atomic<bool> recording_{false};
    std::mutex mtx_;
    webrtc::AudioTransport *transport_ = nullptr;
    std::thread rec_thread_;
  };

  struct OfferObserver : public webrtc::CreateSessionDescriptionObserver {
    std::promise<std::string> promise;
    void OnSuccess(webrtc::SessionDescriptionInterface *desc) override {
      std::string s;
      if (desc) desc->ToString(&s);
      delete desc;
      promise.set_value(std::move(s));
    }
    void OnFailure(webrtc::RTCError e) override {
      std::printf("CreateOffer failed: %s\n", e.message());
      promise.set_value("");
    }
  };
  struct SetLocalObs : public webrtc::SetLocalDescriptionObserverInterface {
    std::promise<bool> promise;
    void OnSetLocalDescriptionComplete(webrtc::RTCError e) override { promise.set_value(e.ok()); }
  };
  struct SetRemoteObs : public webrtc::SetRemoteDescriptionObserverInterface {
    std::promise<bool> promise;
    void OnSetRemoteDescriptionComplete(webrtc::RTCError e) override {
      if (!e.ok()) {
        std::printf("[SetRemoteDescription ERR: %s]\n", e.message() ? e.message() : "unknown");
      }
      promise.set_value(e.ok());
    }
  };

  // Parse host candidate `candidate:... 1 udp <prio> <ip> <port> typ host ...`
  // Keep original IP untouched and rewrite only the port to proxy_port so Windows sockets bound to
  // a specific local NIC IP can reach the INADDR_ANY proxy without cross-interface loopback drops.
  bool rewrite_host_candidate_port(const std::string &cand, uint16_t proxy_port, sockaddr_in &orig_addr_out, std::string &out_cand) {
    std::istringstream iss(cand);
    std::vector<std::string> parts;
    std::string tok;
    while (iss >> tok) parts.push_back(tok);
    if (parts.size() < 8 || (parts[2] != "udp" && parts[2] != "UDP") || parts[6] != "typ" || parts[7] != "host") {
      return false;
    }
    in_addr parsed{};
    if (inet_pton(AF_INET, parts[4].c_str(), &parsed) != 1) {
      return false;
    }
    orig_addr_out = {};
    orig_addr_out.sin_family = AF_INET;
    orig_addr_out.sin_addr = parsed;
    orig_addr_out.sin_port = htons(static_cast<uint16_t>(std::stoi(parts[5])));
    parts[5] = std::to_string(proxy_port);
    std::ostringstream oss;
    for (size_t i = 0; i < parts.size(); ++i) {
      if (i > 0) oss << ' ';
      oss << parts[i];
    }
    out_cand = oss.str();
    return true;
  }

  struct LoopbackPair : public webrtc::PeerConnectionObserver {
    ProxyConfig proxy_cfg;
    std::unique_ptr<UdpImpairmentProxy> proxy;
    swm_session_t *recv_session = nullptr;
    std::unique_ptr<webrtc::Thread> net_t, wrk_t, sig_t;
    webrtc::scoped_refptr<TestSendAudioDeviceModule> send_adm;
    webrtc::scoped_refptr<webrtc::PeerConnectionFactoryInterface> factory;
    webrtc::scoped_refptr<webrtc::PeerConnectionInterface> sender_pc;
    std::atomic<bool> connected{false};
    std::mutex cand_mtx;

    void OnSignalingChange(webrtc::PeerConnectionInterface::SignalingState) override {}
    void OnDataChannel(webrtc::scoped_refptr<webrtc::DataChannelInterface>) override {}
    void OnIceGatheringChange(webrtc::PeerConnectionInterface::IceGatheringState) override {}
    void OnConnectionChange(webrtc::PeerConnectionInterface::PeerConnectionState st) override {
      std::printf("[sender pc state=%d]\n", static_cast<int>(st));
      if (st == webrtc::PeerConnectionInterface::PeerConnectionState::kConnected) {
        connected.store(true, std::memory_order_release);
      }
    }
    void OnIceCandidate(const webrtc::IceCandidate *cand) override {
      if (!cand || !recv_session) return;
      std::string s;
      cand->ToString(&s);
      sockaddr_in orig{};
      std::string rewritten;
      if (rewrite_host_candidate_port(s, proxy->port_for_recv(), orig, rewritten)) {
        if (sent_cand.exchange(true)) return;
        std::printf("[sender cand -> recv] %s\n", rewritten.c_str());
        proxy->set_real_sender_addr(orig);
        swm_session_add_ice_candidate(recv_session, cand->sdp_mid().c_str(), cand->sdp_mline_index(), rewritten.c_str());
      }
    }

    static void on_recv_answer(void *ctx, const char *sdp) {
      auto *self = static_cast<LoopbackPair *>(ctx);
      std::printf("[recv answer len=%zu]\n", std::strlen(sdp));
      std::lock_guard<std::mutex> lk(self->cand_mtx);
      self->pending_answer_sdp = sdp;
    }

    static void on_recv_candidate(void *ctx, const char *mid, int mline, const char *cand) {
      auto *self = static_cast<LoopbackPair *>(ctx);
      sockaddr_in orig{};
      std::string rewritten;
      if (rewrite_host_candidate_port(cand, self->proxy->port_for_sender(), orig, rewritten)) {
        if (self->recv_cand.exchange(true)) return;
        std::printf("[recv cand queued -> sender] %s\n", rewritten.c_str());
        self->proxy->set_real_recv_addr(orig);
        std::lock_guard<std::mutex> lk(self->cand_mtx);
        self->pending_recv_cands.push_back({mid ? mid : "", mline, rewritten});
      }
    }

    struct PendingCand { std::string mid; int mline; std::string cand; };
    std::string pending_answer_sdp;
    std::vector<PendingCand> pending_recv_cands;
    std::atomic<bool> sent_cand{false};
    std::atomic<bool> recv_cand{false};

    bool start(double freq_hz) {
      proxy = std::make_unique<UdpImpairmentProxy>(proxy_cfg);

      swm_config_t cfg{sizeof(swm_config_t), 0, 1};
      swm_callbacks_t cbs{sizeof(swm_callbacks_t), &LoopbackPair::on_recv_answer, &LoopbackPair::on_recv_candidate, nullptr};
      recv_session = swm_session_create(&cfg, &cbs, this);
      if (!recv_session) return false;

      net_t = webrtc::Thread::CreateWithSocketServer();
      wrk_t = webrtc::Thread::Create();
      sig_t = webrtc::Thread::Create();
      net_t->Start(); wrk_t->Start(); sig_t->Start();

      send_adm = webrtc::make_ref_counted<TestSendAudioDeviceModule>(freq_hz);
      webrtc::PeerConnectionFactoryDependencies deps;
      deps.network_thread = net_t.get();
      deps.worker_thread = wrk_t.get();
      deps.signaling_thread = sig_t.get();
      deps.env = webrtc::CreateEnvironment();
      deps.adm = send_adm;
      deps.audio_encoder_factory = webrtc::CreateBuiltinAudioEncoderFactory();
      deps.audio_decoder_factory = webrtc::CreateBuiltinAudioDecoderFactory();
      deps.event_log_factory = std::make_unique<webrtc::RtcEventLogFactory>();
      deps.audio_processing_builder = std::make_unique<webrtc::BuiltinAudioProcessingBuilder>();
      webrtc::EnableMedia(deps);
      factory = webrtc::CreateModularPeerConnectionFactory(std::move(deps));

      webrtc::PeerConnectionInterface::RTCConfiguration pc_cfg;
      pc_cfg.sdp_semantics = webrtc::SdpSemantics::kUnifiedPlan;
      webrtc::PeerConnectionDependencies pc_deps(this);
      sender_pc = factory->CreatePeerConnectionOrError(pc_cfg, std::move(pc_deps)).MoveValue();

      webrtc::AudioOptions audio_opts;
      audio_opts.auto_gain_control = false;
      audio_opts.echo_cancellation = false;
      audio_opts.noise_suppression = false;
      audio_opts.highpass_filter = false;
      auto source = factory->CreateAudioSource(audio_opts);
      auto track = factory->CreateAudioTrack("mic", source.get());

      webrtc::RtpTransceiverInit tinit;
      tinit.direction = webrtc::RtpTransceiverDirection::kSendOnly;
      tinit.stream_ids = {"moonlight-mic"};
      sender_pc->AddTransceiver(track, tinit);

      auto offer_obs = webrtc::make_ref_counted<OfferObserver>();
      auto offer_fut = offer_obs->promise.get_future();
      sender_pc->CreateOffer(offer_obs.get(), {});
      std::string offer_sdp = offer_fut.get();
      if (offer_sdp.empty()) return false;

      webrtc::SdpParseError err;
      auto local_offer = webrtc::CreateSessionDescription(webrtc::SdpType::kOffer, offer_sdp, &err);
      auto sl_obs = webrtc::make_ref_counted<SetLocalObs>();
      auto sl_fut = sl_obs->promise.get_future();
      sender_pc->SetLocalDescription(std::move(local_offer), sl_obs);
      sl_fut.get();

      if (swm_session_set_remote_offer(recv_session, offer_sdp.c_str()) != 0) {
        return false;
      }

      std::string ans;
      {
        std::lock_guard<std::mutex> lk(cand_mtx);
        ans = pending_answer_sdp;
      }
      if (ans.empty()) {
        std::printf("[ERR] missing answer SDP\n");
        return false;
      }
      auto remote_ans = webrtc::CreateSessionDescription(webrtc::SdpType::kAnswer, ans, &err);
      if (!remote_ans) {
        std::printf("[ERR] parse answer: %s\n", err.description.c_str());
        return false;
      }
      auto sr_obs = webrtc::make_ref_counted<SetRemoteObs>();
      auto sr_fut = sr_obs->promise.get_future();
      std::printf("[calling sender SetRemoteDescription]\n");
      sender_pc->SetRemoteDescription(std::move(remote_ans), sr_obs);
      if (sr_fut.wait_for(std::chrono::seconds(4)) != std::future_status::ready || !sr_fut.get()) {
        std::printf("[ERR] sender SetRemoteDescription failed/timed out\n");
        return false;
      }
      std::printf("[sender SetRemoteDescription OK]\n");

      // Wait briefly for ICE candidates if not yet arrived, then feed them.
      auto cand_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
      while (std::chrono::steady_clock::now() < cand_deadline) {
        {
          std::lock_guard<std::mutex> lk(cand_mtx);
          for (const auto &c : pending_recv_cands) {
            std::unique_ptr<webrtc::IceCandidate> ic(webrtc::CreateIceCandidate(c.mid, c.mline, c.cand, &err));
            if (ic) sender_pc->AddIceCandidate(ic.get());
          }
          pending_recv_cands.clear();
        }
        if (connected.load(std::memory_order_acquire)) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
      }

      auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
      while (!connected.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
      }
      return connected.load(std::memory_order_acquire);
    }

    std::vector<int16_t> pull_ms(int duration_ms) {
      std::vector<int16_t> out;
      out.reserve((duration_ms / 10) * 480);
      auto next_tick = std::chrono::steady_clock::now();
      int16_t frame[480];
      for (int t = 0; t < duration_ms; t += 10) {
        next_tick += std::chrono::milliseconds(10);
        std::this_thread::sleep_until(next_tick);
        int n = 0, has = 0;
        swm_session_pull_pcm_10ms(recv_session, frame, 480, &n, &has);
        out.insert(out.end(), frame, frame + n);
      }
      return out;
    }

    void stop() {
      if (sender_pc) { sender_pc->Close(); sender_pc = nullptr; }
      factory = nullptr;
      if (send_adm) { send_adm->Terminate(); send_adm = nullptr; }
      if (sig_t) { sig_t->Stop(); sig_t.reset(); }
      if (wrk_t) { wrk_t->Stop(); wrk_t.reset(); }
      if (net_t) { net_t->Stop(); net_t.reset(); }
      if (recv_session) { swm_session_destroy(recv_session); recv_session = nullptr; }
      proxy.reset();
    }

    ~LoopbackPair() { stop(); }
  };

  struct ToneMetrics {
    double freq_hz = 0.0;
    double rms = 0.0;
    double thdn_pct = 0.0;
    int zero_run_dropouts = 0;
    double zero_dropout_ms = 0.0;
  };

  ToneMetrics analyze_pcm(const std::vector<int16_t> &pcm, double expected_hz) {
    ToneMetrics m{};
    size_t first = pcm.size();
    for (size_t i = 0; i < pcm.size(); ++i) {
      if (std::abs(pcm[i]) > 200) { first = i; break; }
    }
    if (first >= pcm.size() || pcm.size() - first < 9600) {
      return m;
    }
    const size_t margin = 2400;
    size_t start = first + margin;
    size_t end = pcm.size() > margin ? pcm.size() - margin : pcm.size();
    if (end <= start + 4800) { start = first; end = pcm.size(); }

    // Count silent dropout runs >= 2 ms (96 consecutive near-zero samples).
    int run = 0;
    int drop_samples = 0;
    for (size_t i = start; i < end; ++i) {
      if (std::abs(pcm[i]) < 5) {
        ++run;
      } else {
        if (run >= 96) {
          ++m.zero_run_dropouts;
          drop_samples += run;
        }
        run = 0;
      }
    }
    if (run >= 96) {
      ++m.zero_run_dropouts;
      drop_samples += run;
    }
    m.zero_dropout_ms = drop_samples * 1000.0 / 48000.0;

    // Frequency scan around expected_hz (+/- 25 Hz) on an 8192-sample core.
    const size_t n = std::min<size_t>(8192, end - start);
    const size_t base = start + (end - start - n) / 2;
    double best_p = -1.0;
    double best_f = expected_hz;
    constexpr double two_pi = 6.28318530717958647692;
    for (int df = -250; df <= 250; ++df) {
      double f = expected_hz + df * 0.1;
      double w = two_pi * f / 48000.0;
      double re = 0.0, im = 0.0;
      for (size_t i = 0; i < n; ++i) {
        double x = pcm[base + i] / 32768.0;
        re += x * std::cos(w * i);
        im += x * std::sin(w * i);
      }
      double p = re * re + im * im;
      if (p > best_p) { best_p = p; best_f = f; }
    }
    m.freq_hz = best_f;

    // Least-squares sine fit for THD+N and RMS.
    double w = two_pi * best_f / 48000.0;
    double cc = 0, ss = 0, cs = 0, xc = 0, xs = 0, s2 = 0;
    for (size_t i = 0; i < n; ++i) {
      double x = pcm[base + i] / 32768.0;
      double c = std::cos(w * i), s = std::sin(w * i);
      cc += c * c; ss += s * s; cs += c * s; xc += x * c; xs += x * s; s2 += x * x;
    }
    double det = cc * ss - cs * cs;
    double a = (xc * ss - xs * cs) / det;
    double b = (xs * cc - xc * cs) / det;
    double err2 = 0, sig2 = 0;
    for (size_t i = 0; i < n; ++i) {
      double x = pcm[base + i] / 32768.0;
      double fit = a * std::cos(w * i) + b * std::sin(w * i);
      sig2 += fit * fit;
      double e = x - fit;
      err2 += e * e;
    }
    m.rms = std::sqrt(s2 / n);
    m.thdn_pct = std::sqrt(err2 / std::max(sig2, 1e-18)) * 100.0;
    return m;
  }

  void print_stats(const char *label, swm_session_t *s) {
    char buf[2048]{};
    swm_session_get_stats_json(s, buf, sizeof(buf));
    std::printf("[%s] stats=%s\n", label, buf);
  }
}  // namespace

int main() {
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  timeBeginPeriod(1);
  webrtc::WinsockInitializer winsock;
  webrtc::InitializeSSL();

  std::printf("swm_abi_version=%d\n", swm_abi_version());
  bool all_ok = true;

  {
    LoopbackPair pair;
    if (!pair.start(440.0)) {
      std::printf("FAIL: clean start failed\n");
      return 1;
    }
    // Warm up 500ms, then measure 1500ms clean.
    pair.pull_ms(500);
    auto clean_pcm = pair.pull_ms(1500);
    auto cm = analyze_pcm(clean_pcm, 440.0);
    std::printf("[CLEAN] freq=%.2fHz rms=%.4f THD+N=%.3f%% dropouts=%d(%.1fms)\n",
      cm.freq_hz, cm.rms, cm.thdn_pct, cm.zero_run_dropouts, cm.zero_dropout_ms);
    print_stats("CLEAN", pair.recv_session);
    if (std::fabs(cm.freq_hz - 440.0) > 0.5 || cm.zero_run_dropouts != 0) all_ok = false;

    // 15% packet reordering + +/-30ms jitter + 60ms spikes
    pair.proxy_cfg.reorder_prob.store(0.18);
    pair.proxy_cfg.jitter_max_ms.store(30);
    pair.proxy_cfg.spike_ms.store(60);
    pair.proxy_cfg.spike_prob.store(0.05);
    pair.pull_ms(500);
    auto jit_pcm = pair.pull_ms(2000);
    auto jm = analyze_pcm(jit_pcm, 440.0);
    std::printf("[JITTER+REORDER] freq=%.2fHz rms=%.4f THD+N=%.3f%% dropouts=%d(%.1fms)\n",
      jm.freq_hz, jm.rms, jm.thdn_pct, jm.zero_run_dropouts, jm.zero_dropout_ms);
    print_stats("JITTER+REORDER", pair.recv_session);
    if (std::fabs(jm.freq_hz - 440.0) > 1.0 || jm.zero_run_dropouts > 1) all_ok = false;

    // 10% random loss + 3-packet burst loss
    pair.proxy_cfg.reorder_prob.store(0.05);
    pair.proxy_cfg.jitter_max_ms.store(15);
    pair.proxy_cfg.spike_ms.store(0);
    pair.proxy_cfg.loss_prob.store(0.10);
    pair.proxy_cfg.burst_len.store(3);
    pair.proxy_cfg.burst_prob.store(0.03);
    pair.pull_ms(400);
    auto loss_pcm = pair.pull_ms(2000);
    auto lm = analyze_pcm(loss_pcm, 440.0);
    std::printf("[LOSS10+BURST] freq=%.2fHz rms=%.4f THD+N=%.3f%% dropouts=%d(%.1fms)\n",
      lm.freq_hz, lm.rms, lm.thdn_pct, lm.zero_run_dropouts, lm.zero_dropout_ms);
    print_stats("LOSS10+BURST", pair.recv_session);
    if (std::fabs(lm.freq_hz - 440.0) > 1.5) all_ok = false;

    // Mute -> silence, Unmute -> 440 Hz returns
    pair.proxy_cfg.loss_prob.store(0.0);
    pair.proxy_cfg.burst_len.store(0);
    pair.proxy_cfg.jitter_max_ms.store(0);
    pair.proxy_cfg.reorder_prob.store(0.0);
    pair.send_adm->set_muted(true);
    pair.pull_ms(300);
    auto mute_pcm = pair.pull_ms(500);
    int16_t max_mute = 0;
    for (int16_t s : mute_pcm) max_mute = std::max<int16_t>(max_mute, std::abs(s));
    pair.send_adm->set_muted(false);
    pair.pull_ms(300);
    auto unmute_pcm = pair.pull_ms(1000);
    auto um = analyze_pcm(unmute_pcm, 440.0);
    std::printf("[MUTE/UNMUTE] mute_peak=%d unmute_freq=%.2fHz unmute_rms=%.4f\n", max_mute, um.freq_hz, um.rms);
    if (max_mute > 50 || std::fabs(um.freq_hz - 440.0) > 0.5) all_ok = false;
    pair.stop();
  }

  // Reconnect + Dual simultaneous session isolation (440 Hz + 880 Hz)
  {
    LoopbackPair p1, p2;
    if (!p1.start(440.0) || !p2.start(880.0)) {
      std::printf("FAIL: dual session start failed\n");
      return 1;
    }
    p1.pull_ms(400);
    p2.pull_ms(400);
    std::vector<int16_t> out1, out2;
    std::thread t1([&] { out1 = p1.pull_ms(1200); });
    std::thread t2([&] { out2 = p2.pull_ms(1200); });
    t1.join(); t2.join();
    auto m1 = analyze_pcm(out1, 440.0);
    auto m2 = analyze_pcm(out2, 880.0);
    std::printf("[DUAL] session1_freq=%.2fHz (exp 440) session2_freq=%.2fHz (exp 880)\n", m1.freq_hz, m2.freq_hz);
    if (std::fabs(m1.freq_hz - 440.0) > 0.5 || std::fabs(m2.freq_hz - 880.0) > 0.5) all_ok = false;
  }

  timeEndPeriod(1);
  std::printf("OVERALL=%s\n", all_ok ? "PASS" : "FAIL");
  return all_ok ? 0 : 1;
}
