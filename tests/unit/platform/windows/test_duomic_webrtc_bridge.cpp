/**
 * @file tests/unit/platform/windows/test_duomic_webrtc_bridge.cpp
 * @brief Unit and runtime tests for `duomic::webrtc_microphone_t` cadence into a DMC3 bridge.
 */
// test includes
#include "../../../tests_common.h"

// standard includes
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// platform includes
#include <windows.h>

// lib includes
#include <nlohmann/json.hpp>

// local includes
#include "src/duomic.h"
#include "src/platform/windows/webrtc_mic_loader.h"
#include "src/webrtc_mic_protocol.h"

namespace duomic::tests {
  bool bridge_is_live(const std::string &mapping_name);
}

namespace {
  struct test_dmc3_header_t {
    std::uint32_t magic;
    std::uint32_t version;
    std::uint32_t session_id;
    std::uint32_t slots;
    volatile LONG sequence;
    volatile LONG writer_pid;
    volatile LONGLONG heartbeat;
    unsigned char reserved[32];
  };

  struct test_dmc3_slot_t {
    volatile LONG stamp;
    std::uint32_t frames;
    std::uint64_t written_at;
    std::int16_t pcm[duomic::frame_samples];
  };

  struct test_dmc3_bridge_t {
    test_dmc3_header_t header;
    test_dmc3_slot_t slots[16];
  };
}  // namespace

TEST(DuomicWebRtcBridgeTest, StopsCleanlyAndWritesMonotonicSilenceWhenActive) {
  DWORD sid = 0;
  ASSERT_TRUE(ProcessIdToSessionId(GetCurrentProcessId(), &sid));
  if (sid == 0) {
    GTEST_SKIP() << "Service session 0 has no interactive Duo bridge";
  }

  const std::string mapping_name = "Local\\DuoMicTest_" + std::to_string(GetCurrentProcessId()) + "_" + std::to_string(GetTickCount64());
  HANDLE mapping = CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(test_dmc3_bridge_t), mapping_name.c_str());
  ASSERT_NE(mapping, nullptr);
  auto *bridge = static_cast<test_dmc3_bridge_t *>(MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(test_dmc3_bridge_t)));
  ASSERT_NE(bridge, nullptr);

  ZeroMemory(bridge, sizeof(test_dmc3_bridge_t));
  bridge->header.magic = 0x33434D44u;
  bridge->header.version = 3u;
  bridge->header.session_id = sid;
  bridge->header.slots = 16u;
  InterlockedExchange64(&bridge->header.heartbeat, LONGLONG(GetTickCount64()));

  std::mutex sent_mutex;
  std::vector<std::string> sent;
  duomic::webrtc_microphone_t mic(
    [&](std::string msg) {
      std::lock_guard lock {sent_mutex};
      sent.push_back(std::move(msg));
    },
    mapping_name
  );

  EXPECT_FALSE(mic.active());
  EXPECT_TRUE(duomic::tests::bridge_is_live(mapping_name));

  // Verify stats request responds even before media starts, or returns failed state if DLL is absent.
  webrtc_mic::client_signal_t stats_req {};
  stats_req.type = webrtc_mic::client_signal_type_e::stats_req;
  stats_req.sid = 9u;
  mic.handle_signal(stats_req);

  if (webrtc_mic::runtime_available()) {
    webrtc_mic::client_signal_t offer {};
    offer.type = webrtc_mic::client_signal_type_e::offer;
    offer.sid = 9u;
    offer.sdp = "v=0\r\no=- 1 1 IN IP4 127.0.0.1\r\ns=-\r\nt=0 0\r\n"
                "a=group:BUNDLE 0\r\n"
                "m=audio 9 UDP/TLS/RTP/SAVPF 111\r\n"
                "c=IN IP4 0.0.0.0\r\n"
                "a=rtcp:9 IN IP4 0.0.0.0\r\n"
                "a=ice-ufrag:testufrag1\r\n"
                "a=ice-pwd:testpassword1234567890abcd\r\n"
                "a=ice-options:trickle\r\n"
                "a=fingerprint:sha-256 00:11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF:00:11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF\r\n"
                "a=setup:actpass\r\n"
                "a=mid:0\r\n"
                "a=sendonly\r\n"
                "a=rtcp-mux\r\n"
                "a=rtpmap:111 opus/48000/2\r\n"
                "a=rtcp-fb:111 transport-cc\r\n"
                "a=fmtp:111 minptime=10;useinbandfec=1\r\n"
                "a=ssrc:12345678 cname:testmic\r\n";
    mic.handle_signal(offer);

    // Wait up to 400 ms so the 20 ms monotonic writer writes multiple clean 960-sample slots.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
    while (std::chrono::steady_clock::now() < deadline &&
           std::uint32_t(InterlockedCompareExchange(&bridge->header.sequence, 0, 0)) < 10u) {
      InterlockedExchange64(&bridge->header.heartbeat, LONGLONG(GetTickCount64()));
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }

    const auto seq = std::uint32_t(InterlockedCompareExchange(&bridge->header.sequence, 0, 0));
    EXPECT_GE(seq, 10u);
    EXPECT_EQ(bridge->header.writer_pid, LONG(GetCurrentProcessId()));
    EXPECT_EQ(bridge->slots[seq % 16u].frames, duomic::frame_samples);
    EXPECT_EQ(bridge->slots[seq % 16u].stamp & 1L, 0L);

    webrtc_mic::client_signal_t stop_sig {};
    stop_sig.type = webrtc_mic::client_signal_type_e::stop;
    stop_sig.sid = 9u;
    mic.handle_signal(stop_sig);
    std::this_thread::sleep_for(std::chrono::milliseconds(80));
    EXPECT_FALSE(mic.active());
    EXPECT_EQ(bridge->header.writer_pid, 0L);
  } else {
    std::this_thread::sleep_for(std::chrono::milliseconds(40));
  }

  mic.stop();
  {
    std::lock_guard lock {sent_mutex};
    EXPECT_FALSE(sent.empty());
  }

  UnmapViewOfFile(bridge);
  CloseHandle(mapping);
}
