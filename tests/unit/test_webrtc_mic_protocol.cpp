/**
 * @file tests/unit/test_webrtc_mic_protocol.cpp
 * @brief Unit tests for WebRTC microphone signaling validation, serialization, and post-NetEq DSP.
 */
// test includes
#include "../tests_common.h"

// standard includes
#include <array>
#include <cmath>
#include <string>
#include <vector>

// lib includes
#include <nlohmann/json.hpp>

// local includes
#include "src/platform/windows/webrtc_mic_dsp.h"
#include "src/webrtc_mic_protocol.h"

TEST(WebRtcMicProtocolTest, RequiresFeatureBitProtocol13AndEncryption) {
  EXPECT_TRUE(webrtc_mic::allowed(webrtc_mic::client_feature, 13, true));
  EXPECT_TRUE(webrtc_mic::allowed(webrtc_mic::client_feature | 0x04u, 13, true));
  EXPECT_FALSE(webrtc_mic::allowed(0x04u, 13, true));
  EXPECT_FALSE(webrtc_mic::allowed(webrtc_mic::client_feature, 12, true));
  EXPECT_FALSE(webrtc_mic::allowed(webrtc_mic::client_feature, 13, false));
}

TEST(WebRtcMicProtocolTest, ParsesValidClientSignals) {
  webrtc_mic::client_signal_t sig {};

  ASSERT_TRUE(webrtc_mic::parse_client_signal(
    R"({"v":1,"sid":42,"type":"offer","sdp":"v=0\r\nm=audio 9 UDP/TLS/RTP/SAVPF 111\r\n","muted":true,"gain":175})",
    sig
  ));
  EXPECT_EQ(sig.type, webrtc_mic::client_signal_type_e::offer);
  EXPECT_EQ(sig.sid, 42u);
  EXPECT_TRUE(sig.muted);
  EXPECT_EQ(sig.gain, 175);

  ASSERT_TRUE(webrtc_mic::parse_client_signal(
    R"({"v":1,"sid":42,"type":"candidate","mid":"0","mline":0,"candidate":"candidate:1 1 UDP 2122252543 192.168.1.2 50000 typ host"})",
    sig
  ));
  EXPECT_EQ(sig.type, webrtc_mic::client_signal_type_e::candidate);
  EXPECT_EQ(sig.mid, "0");
  EXPECT_EQ(sig.mline, 0);

  ASSERT_TRUE(webrtc_mic::parse_client_signal(R"({"v":1,"sid":42,"type":"mute","muted":true})", sig));
  EXPECT_EQ(sig.type, webrtc_mic::client_signal_type_e::mute);
  EXPECT_TRUE(sig.muted);

  ASSERT_TRUE(webrtc_mic::parse_client_signal(R"({"v":1,"sid":42,"type":"gain","gain":250})", sig));
  EXPECT_EQ(sig.type, webrtc_mic::client_signal_type_e::gain);
  EXPECT_EQ(sig.gain, 250);

  ASSERT_TRUE(webrtc_mic::parse_client_signal(R"({"v":1,"sid":42,"type":"stop"})", sig));
  EXPECT_EQ(sig.type, webrtc_mic::client_signal_type_e::stop);

  ASSERT_TRUE(webrtc_mic::parse_client_signal(R"({"v":1,"sid":42,"type":"stats_req"})", sig));
  EXPECT_EQ(sig.type, webrtc_mic::client_signal_type_e::stats_req);
}

TEST(WebRtcMicProtocolTest, RejectsMalformedAndOutOfRangeClientSignals) {
  webrtc_mic::client_signal_t sig {};
  EXPECT_FALSE(webrtc_mic::parse_client_signal("", sig));
  EXPECT_FALSE(webrtc_mic::parse_client_signal("not json", sig));
  EXPECT_FALSE(webrtc_mic::parse_client_signal(R"({"v":2,"sid":1,"type":"stop"})", sig));
  EXPECT_FALSE(webrtc_mic::parse_client_signal(R"({"v":1,"sid":0,"type":"stop"})", sig));
  EXPECT_FALSE(webrtc_mic::parse_client_signal(R"({"v":1,"sid":1,"type":"offer","sdp":""})", sig));
  EXPECT_FALSE(webrtc_mic::parse_client_signal(R"({"v":1,"sid":1,"type":"candidate","mline":-1,"candidate":"c"})", sig));
  EXPECT_FALSE(webrtc_mic::parse_client_signal(R"({"v":1,"sid":1,"type":"candidate","mline":0,"candidate":""})", sig));
  EXPECT_FALSE(webrtc_mic::parse_client_signal(R"({"v":1,"sid":1,"type":"gain","gain":301})", sig));
  EXPECT_FALSE(webrtc_mic::parse_client_signal(R"({"v":1,"sid":1,"type":"gain","gain":-1})", sig));
  EXPECT_FALSE(webrtc_mic::parse_client_signal(R"({"v":1,"sid":1,"type":"unknown"})", sig));

  std::string huge(webrtc_mic::max_signal_bytes + 1, 'a');
  EXPECT_FALSE(webrtc_mic::parse_client_signal(huge, sig));
}

TEST(WebRtcMicProtocolTest, SerializesHostSignalsWithinBounds) {
  const auto ans = nlohmann::json::parse(webrtc_mic::serialize_answer(7u, "v=0\r\n"));
  EXPECT_EQ(ans["v"], 1);
  EXPECT_EQ(ans["sid"], 7);
  EXPECT_EQ(ans["type"], "answer");
  EXPECT_EQ(ans["sdp"], "v=0\r\n");

  const auto cand = nlohmann::json::parse(webrtc_mic::serialize_candidate(7u, "0", 0, "candidate:1"));
  EXPECT_EQ(cand["type"], "candidate");
  EXPECT_EQ(cand["candidate"], "candidate:1");

  const auto st = nlohmann::json::parse(webrtc_mic::serialize_state(7u, "connected", "ice_ok"));
  EXPECT_EQ(st["type"], "state");
  EXPECT_EQ(st["state"], "connected");
  EXPECT_EQ(st["reason"], "ice_ok");

  const auto stats = nlohmann::json::parse(webrtc_mic::serialize_stats(7u, nlohmann::json {{"packetsReceived", 50}}));
  EXPECT_EQ(stats["type"], "stats");
  EXPECT_EQ(stats["stats"]["packetsReceived"], 50);

  std::string oversized(webrtc_mic::max_signal_bytes, 'x');
  EXPECT_TRUE(webrtc_mic::serialize_answer(7u, oversized).empty());
}

TEST(WebRtcMicDspTest, AppliesSmoothMuteGainAndSoftLimiter) {
  webrtc_mic::dsp_processor_t dsp;
  std::array<std::int16_t, 480> input {};
  std::array<float, 480> output {};
  for (std::size_t i = 0; i < input.size(); ++i) {
    input[i] = static_cast<std::int16_t>(std::lround(24000.0 * std::sin(2.0 * 3.14159265358979 * 440.0 * static_cast<double>(i) / 48000.0)));
  }

  dsp.process_to_float(input.data(), output.data(), output.size(), false, 300);
  EXPECT_EQ(dsp.total_samples(), 480u);
  EXPECT_GT(dsp.total_limited_samples(), 0u);
  EXPECT_LE(dsp.peak(), 1.0f);
  for (float s : output) {
    EXPECT_GE(s, -1.0f);
    EXPECT_LE(s, 1.0f);
  }

  // Smooth mute should reach zero within ramp_samples (240 samples).
  dsp.process_to_float(input.data(), output.data(), output.size(), true, 300);
  EXPECT_FLOAT_EQ(output.back(), 0.0f);
}

TEST(WebRtcMicDspTest, ResamplesAndUpmixesMonoToInterleavedStereo) {
  std::vector<float> src(480);
  for (std::size_t i = 0; i < src.size(); ++i) {
    src[i] = 0.5f * std::sin(2.0f * 3.14159265f * 440.0f * static_cast<float>(i) / 48000.0f);
  }

  std::vector<float> stereo_48k(480 * 2);
  webrtc_mic::mono_f32_to_interleaved(src.data(), src.size(), 48000, stereo_48k.data(), 480, 48000, 2);
  for (std::size_t i = 0; i < 480; ++i) {
    EXPECT_FLOAT_EQ(stereo_48k[i * 2], src[i]);
    EXPECT_FLOAT_EQ(stereo_48k[i * 2 + 1], src[i]);
  }

  std::vector<float> mono_44k(441);
  webrtc_mic::mono_f32_to_interleaved(src.data(), src.size(), 48000, mono_44k.data(), 441, 44100, 1);
  EXPECT_FLOAT_EQ(mono_44k[0], src[0]);
  EXPECT_NEAR(mono_44k[220], src[239], 0.05f);
}
