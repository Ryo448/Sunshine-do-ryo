/**
 * @file tests/unit/test_velvet_multitouch.cpp
 * @brief Unit tests for Velvet Multi-Touch Frame v1 negotiation, wire decoding, queue overload, and atomic Windows injection.
 */

#include "../tests_common.h"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#ifdef _WIN32
  #ifndef WINVER
    #define WINVER 0x0A00
  #endif
  #include <Windows.h>
#endif

extern "C" {
#include <moonlight-common-c/src/Input.h>
#include <moonlight-common-c/src/Limelight.h>
}

#include "src/config.h"
#include "src/globals.h"
#include "src/input.h"
#include "src/platform/common.h"
#include "src/platform/virtualhid_input.h"
#include "src/utility.h"
#include "src/velvet_multitouch.h"

namespace platf::testing {
#ifdef _WIN32
  using create_synthetic_pointer_device_fn = HSYNTHETICPOINTERDEVICE(WINAPI *)(POINTER_INPUT_TYPE, ULONG, POINTER_FEEDBACK_MODE);
  using inject_synthetic_pointer_input_fn = BOOL(WINAPI *)(HSYNTHETICPOINTERDEVICE, CONST POINTER_TYPE_INFO *, UINT32);
  using destroy_synthetic_pointer_device_fn = VOID(WINAPI *)(HSYNTHETICPOINTERDEVICE);

  void set_synthetic_touch_test_hooks(
    create_synthetic_pointer_device_fn create_fn,
    inject_synthetic_pointer_input_fn inject_fn,
    destroy_synthetic_pointer_device_fn destroy_fn
  );
#endif
}  // namespace platf::testing

namespace {

  struct wire_contact_spec_t {
    std::uint32_t pointer_id {};
    std::uint8_t state {};
    std::uint16_t rotation {velvet_multitouch::rotation_unknown};
    float x {};
    float y {};
    float pressure {};
    float area_major {};
    float area_minor {};
  };

  struct wire_frame_spec_t {
    velvet_multitouch::frame_kind_e kind {velvet_multitouch::frame_kind_e::move};
    std::uint32_t sequence {1};
    std::uint32_t generation {1};
    std::uint32_t timestamp_us {0};
    std::vector<wire_contact_spec_t> contacts;
  };

  input::touch_port_t make_touch_port(int width, int height) {
    input::touch_port_t viewport {};
    viewport.offset_x = 0;
    viewport.offset_y = 0;
    viewport.width = width;
    viewport.height = height;
    viewport.logical_width = width;
    viewport.logical_height = height;
    viewport.env_width = width;
    viewport.env_height = height;
    viewport.client_offsetX = 0.0F;
    viewport.client_offsetY = 0.0F;
    viewport.scalar_inv = 1.0F;
    viewport.scalar_tpcoords = 1.0F;
    viewport.env_logical_width = width;
    viewport.env_logical_height = height;
    return viewport;
  }

  void append_u16_le(std::vector<std::uint8_t> &buf, std::uint16_t v) {
    buf.push_back(static_cast<std::uint8_t>(v & 0xFFU));
    buf.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFFU));
  }

  void append_u32_le(std::vector<std::uint8_t> &buf, std::uint32_t v) {
    buf.push_back(static_cast<std::uint8_t>(v & 0xFFU));
    buf.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFFU));
    buf.push_back(static_cast<std::uint8_t>((v >> 16) & 0xFFU));
    buf.push_back(static_cast<std::uint8_t>((v >> 24) & 0xFFU));
  }

  void append_f32_le(std::vector<std::uint8_t> &buf, float v) {
    append_u32_le(buf, std::bit_cast<std::uint32_t>(v));
  }

  std::vector<std::uint8_t> build_touch_frame_packet(const std::vector<wire_frame_spec_t> &frames, std::uint8_t version = 1, std::uint16_t flags = 0) {
    std::vector<std::uint8_t> buf(8, 0);
    buf.push_back(version);
    buf.push_back(static_cast<std::uint8_t>(frames.size()));
    append_u16_le(buf, flags);

    for (const auto &frame : frames) {
      buf.push_back(static_cast<std::uint8_t>(frame.kind));
      buf.push_back(static_cast<std::uint8_t>(frame.contacts.size()));
      append_u16_le(buf, 0);
      append_u32_le(buf, frame.sequence);
      append_u32_le(buf, frame.generation);
      append_u32_le(buf, frame.timestamp_us);

      for (const auto &c : frame.contacts) {
        append_u32_le(buf, c.pointer_id);
        buf.push_back(c.state);
        buf.push_back(0);
        append_u16_le(buf, c.rotation);
        append_f32_le(buf, c.x);
        append_f32_le(buf, c.y);
        append_f32_le(buf, c.pressure);
        append_f32_le(buf, c.area_major);
        append_f32_le(buf, c.area_minor);
      }
    }

    const auto declared = static_cast<std::uint32_t>(buf.size() - sizeof(std::uint32_t));
    buf[0] = static_cast<std::uint8_t>((declared >> 24) & 0xFFU);
    buf[1] = static_cast<std::uint8_t>((declared >> 16) & 0xFFU);
    buf[2] = static_cast<std::uint8_t>((declared >> 8) & 0xFFU);
    buf[3] = static_cast<std::uint8_t>(declared & 0xFFU);
    const auto magic = velvet_multitouch::packet_magic;
    buf[4] = static_cast<std::uint8_t>(magic & 0xFFU);
    buf[5] = static_cast<std::uint8_t>((magic >> 8) & 0xFFU);
    buf[6] = static_cast<std::uint8_t>((magic >> 16) & 0xFFU);
    buf[7] = static_cast<std::uint8_t>((magic >> 24) & 0xFFU);
    return buf;
  }

#ifdef _WIN32
  struct recorded_inject_call_t {
    HSYNTHETICPOINTERDEVICE device {};
    std::vector<POINTER_TYPE_INFO> pointers;
  };

  struct mock_synthetic_env_t {
    std::mutex mutex;
    std::vector<recorded_inject_call_t> calls;
    int create_count {};
    int destroy_count {};
    int fail_next_injections {};
    DWORD forced_error {ERROR_ACCESS_DENIED};
  };

  mock_synthetic_env_t &mock_env() {
    static mock_synthetic_env_t env;
    return env;
  }

  HSYNTHETICPOINTERDEVICE WINAPI fake_create_device(POINTER_INPUT_TYPE, ULONG, POINTER_FEEDBACK_MODE) {
    auto &env = mock_env();
    std::lock_guard lock {env.mutex};
    ++env.create_count;
    return reinterpret_cast<HSYNTHETICPOINTERDEVICE>(static_cast<std::uintptr_t>(0x1000 + env.create_count));
  }

  BOOL WINAPI fake_inject_input(HSYNTHETICPOINTERDEVICE device, CONST POINTER_TYPE_INFO *pointer_info, UINT32 count) {
    auto &env = mock_env();
    std::lock_guard lock {env.mutex};
    if (env.fail_next_injections > 0) {
      --env.fail_next_injections;
      SetLastError(env.forced_error);
      return FALSE;
    }
    recorded_inject_call_t rec;
    rec.device = device;
    rec.pointers.assign(pointer_info, pointer_info + count);
    env.calls.push_back(std::move(rec));
    return TRUE;
  }

  VOID WINAPI fake_destroy_device(HSYNTHETICPOINTERDEVICE) {
    auto &env = mock_env();
    std::lock_guard lock {env.mutex};
    ++env.destroy_count;
  }

  class VelvetMultiTouchWindowsTest: public ::testing::Test {
  protected:
    void SetUp() override {
      orig_input_ = config::input;
      config::input.mouse = true;
      config::input.native_pen_touch = true;

      {
        auto &env = mock_env();
        std::lock_guard lock {env.mutex};
        env.calls.clear();
        env.create_count = 0;
        env.destroy_count = 0;
        env.fail_next_injections = 0;
      }

      platf::testing::set_synthetic_touch_test_hooks(fake_create_device, fake_inject_input, fake_destroy_device);

      auto platform_input = platf::input();
      ASSERT_TRUE(platform_input);
      auto &lvh_ctx = platf::virtualhid::get_input_context(platform_input);
      lvh_ctx = platf::virtualhid::input_context_t {lvh::BackendKind::fake};
      lvh_ctx_ = &lvh_ctx;
      input::testing::set_platform_input(std::move(platform_input));
    }

    void TearDown() override {
      input::testing::set_input_task_sink({});
      input::terminate_gamepads();
      input::testing::set_platform_input({});
      platf::testing::set_synthetic_touch_test_hooks(nullptr, nullptr, nullptr);
      config::input = orig_input_;
      lvh_ctx_ = nullptr;
    }

    platf::virtualhid::input_context_t *lvh_ctx_ {nullptr};
    config::input_t orig_input_;
  };
#endif

}  // namespace

TEST(VelvetMultiTouchProtocolTest, ValidatesMalformedPacketsStrictly) {
  const auto valid = build_touch_frame_packet({
    wire_frame_spec_t {
      velvet_multitouch::frame_kind_e::transition,
      1,
      1,
      1000,
      {{1, velvet_multitouch::contact_state_down, 90, 0.5f, 0.5f, 0.8f, 0.02f, 0.02f}},
    },
  });
  EXPECT_TRUE(input::testing::is_valid_input_packet(valid));

  // Bad version
  EXPECT_FALSE(input::testing::is_valid_input_packet(build_touch_frame_packet({
    wire_frame_spec_t {velvet_multitouch::frame_kind_e::cancel_all, 1, 1, 0, {}},
  },
                                                                               2)));

  // CANCEL_ALL with contacts must fail
  EXPECT_FALSE(input::testing::is_valid_input_packet(build_touch_frame_packet({
    wire_frame_spec_t {
      velvet_multitouch::frame_kind_e::cancel_all,
      1,
      1,
      0,
      {{1, velvet_multitouch::contact_state_cancel, velvet_multitouch::rotation_unknown, 0.5f, 0.5f, 0.f, 0.f, 0.f}},
    },
  })));

  // Duplicate pointer IDs in same frame
  EXPECT_FALSE(input::testing::is_valid_input_packet(build_touch_frame_packet({
    wire_frame_spec_t {
      velvet_multitouch::frame_kind_e::move,
      2,
      1,
      0,
      {
        {7, velvet_multitouch::contact_state_move, 0, 0.2f, 0.2f, 0.5f, 0.f, 0.f},
        {7, velvet_multitouch::contact_state_move, 0, 0.3f, 0.3f, 0.5f, 0.f, 0.f},
      },
    },
  })));

  // Out-of-range coordinate or NaN
  EXPECT_FALSE(input::testing::is_valid_input_packet(build_touch_frame_packet({
    wire_frame_spec_t {
      velvet_multitouch::frame_kind_e::move,
      2,
      1,
      0,
      {{1, velvet_multitouch::contact_state_move, 0, 1.5f, 0.5f, 0.5f, 0.f, 0.f}},
    },
  })));
  EXPECT_FALSE(input::testing::is_valid_input_packet(build_touch_frame_packet({
    wire_frame_spec_t {
      velvet_multitouch::frame_kind_e::move,
      2,
      1,
      0,
      {{1, velvet_multitouch::contact_state_move, 0, std::numeric_limits<float>::quiet_NaN(), 0.5f, 0.5f, 0.f, 0.f}},
    },
  })));

  // Non-increasing sequence or generation mismatch inside multi-frame packet
  EXPECT_FALSE(input::testing::is_valid_input_packet(build_touch_frame_packet({
    wire_frame_spec_t {velvet_multitouch::frame_kind_e::move, 5, 1, 0, {{1, velvet_multitouch::contact_state_move, 0, 0.2f, 0.2f, 0.5f, 0.f, 0.f}}},
    wire_frame_spec_t {velvet_multitouch::frame_kind_e::move, 5, 1, 0, {{1, velvet_multitouch::contact_state_move, 0, 0.3f, 0.2f, 0.5f, 0.f, 0.f}}},
  })));
  EXPECT_FALSE(input::testing::is_valid_input_packet(build_touch_frame_packet({
    wire_frame_spec_t {velvet_multitouch::frame_kind_e::move, 5, 1, 0, {{1, velvet_multitouch::contact_state_move, 0, 0.2f, 0.2f, 0.5f, 0.f, 0.f}}},
    wire_frame_spec_t {velvet_multitouch::frame_kind_e::move, 6, 2, 0, {{1, velvet_multitouch::contact_state_move, 0, 0.3f, 0.2f, 0.5f, 0.f, 0.f}}},
  })));
}

TEST(VelvetMultiTouchProtocolTest, RecoversLostMoveFromHistoryDedupsAndNeverResurrectsReleasedFinger) {
  velvet_multitouch::session_state_t state;

  // seq=1 gen=1: DOWN pointer 3
  const auto down_pkt = build_touch_frame_packet({
    wire_frame_spec_t {
      velvet_multitouch::frame_kind_e::transition,
      1,
      1,
      0,
      {{3, velvet_multitouch::contact_state_down, 0, 0.2f, 0.4f, 1.f, 0.f, 0.f}},
    },
  });
  ASSERT_EQ(state.accept_packet(down_pkt).size(), 1U);
  EXPECT_EQ(state.active_contact_count(), 1U);

  // Simulate seq=2 MOVE packet dropped; seq=3 carries [seq=2, seq=3] in history!
  const auto move_with_history = build_touch_frame_packet({
    wire_frame_spec_t {
      velvet_multitouch::frame_kind_e::move,
      2,
      1,
      10,
      {{3, velvet_multitouch::contact_state_move, 0, 0.25f, 0.4f, 1.f, 0.f, 0.f}},
    },
    wire_frame_spec_t {
      velvet_multitouch::frame_kind_e::move,
      3,
      1,
      20,
      {{3, velvet_multitouch::contact_state_move, 0, 0.30f, 0.4f, 1.f, 0.f, 0.f}},
    },
  });
  const auto recovered = state.accept_packet(move_with_history);
  ASSERT_EQ(recovered.size(), 2U);
  EXPECT_EQ(recovered[0].sequence, 2U);
  EXPECT_EQ(recovered[1].sequence, 3U);

  // Duplicate/reordered packet carrying [seq=2, seq=3] again must be deduped completely.
  EXPECT_TRUE(state.accept_packet(move_with_history).empty());

  // Release pointer 3 in seq=4 gen=2
  const auto up_pkt = build_touch_frame_packet({
    wire_frame_spec_t {
      velvet_multitouch::frame_kind_e::transition,
      4,
      2,
      30,
      {{3, velvet_multitouch::contact_state_up, 0, 0.35f, 0.4f, 0.f, 0.f, 0.f}},
    },
  });
  ASSERT_EQ(state.accept_packet(up_pkt).size(), 1U);
  EXPECT_EQ(state.active_contact_count(), 0U);

  // Delayed/late MOVE arriving with old generation=1 even with newer seq=5 must NOT resurrect pointer 3!
  const auto stale_move = build_touch_frame_packet({
    wire_frame_spec_t {
      velvet_multitouch::frame_kind_e::move,
      5,
      1,
      40,
      {{3, velvet_multitouch::contact_state_move, 0, 0.32f, 0.4f, 1.f, 0.f, 0.f}},
    },
  });
  EXPECT_TRUE(state.accept_packet(stale_move).empty());
  EXPECT_EQ(state.active_contact_count(), 0U);

  // Pointer ID 3 reused cleanly in generation 3
  const auto reuse_down = build_touch_frame_packet({
    wire_frame_spec_t {
      velvet_multitouch::frame_kind_e::transition,
      6,
      3,
      50,
      {{3, velvet_multitouch::contact_state_down, 0, 0.8f, 0.8f, 1.f, 0.f, 0.f}},
    },
  });
  ASSERT_EQ(state.accept_packet(reuse_down).size(), 1U);
  EXPECT_EQ(state.active_contact_count(), 1U);
}

#ifdef _WIN32
TEST_F(VelvetMultiTouchWindowsTest, CapabilityFollowsConfigAndDesktopApiAvailability) {
  EXPECT_TRUE(platf::supports_atomic_touch_frames());
  EXPECT_NE(platf::get_capabilities() & platf::platform_caps::velvet_multi_touch, 0U);

  config::input.native_pen_touch = false;
  EXPECT_FALSE(platf::supports_atomic_touch_frames());
  EXPECT_EQ(platf::get_capabilities() & platf::platform_caps::velvet_multi_touch, 0U);
}

TEST_F(VelvetMultiTouchWindowsTest, LegacyHostFallbackStaysIntactWhenClientUsesLegacyPacket) {
  auto session_mail = std::make_shared<safe::mail_raw_t>();
  auto stream_input = input::alloc(session_mail, "legacy-touch-client");
  ASSERT_NE(stream_input, nullptr);
  auto &client = platf::virtualhid::get_client_context(input::testing::client_context(stream_input));
  ASSERT_NE(client.touch, nullptr);

  input::testing::set_input_task_sink([](std::shared_ptr<input::input_t>) {});
  session_mail->event<input::touch_port_t>(mail::touch_port)->raise(make_touch_port(1920, 1080));

  SS_TOUCH_PACKET legacy {};
  legacy.header.size = util::endian::big<std::uint32_t>(sizeof(legacy) - sizeof(legacy.header.size));
  legacy.header.magic = util::endian::little<std::uint32_t>(SS_TOUCH_MAGIC);
  legacy.eventType = LI_TOUCH_EVENT_DOWN;
  legacy.pointerId = util::endian::little<std::uint32_t>(1);
  const auto half_bits = util::endian::little(std::bit_cast<std::uint32_t>(0.5F));
  std::memcpy(legacy.x, &half_bits, sizeof(half_bits));
  std::memcpy(legacy.y, &half_bits, sizeof(half_bits));
  std::vector<std::uint8_t> bytes(sizeof(legacy));
  std::memcpy(bytes.data(), &legacy, sizeof(legacy));

  input::passthrough(stream_input, std::move(bytes));
  input::testing::process_queued_messages(stream_input);

  EXPECT_EQ(client.touch->submit_count(), 1U);
  EXPECT_TRUE(mock_env().calls.empty());
}

TEST_F(VelvetMultiTouchWindowsTest, SimultaneousContactsArriveTogetherAndFinalUpPositionIsAppliedBeforeRelease) {
  auto session_mail = std::make_shared<safe::mail_raw_t>();
  auto stream_input = input::alloc(session_mail, "atomic-touch-client");
  ASSERT_NE(stream_input, nullptr);
  input::testing::set_input_task_sink([](std::shared_ptr<input::input_t>) {});
  session_mail->event<input::touch_port_t>(mail::touch_port)->raise(make_touch_port(1000, 500));

  // Two-finger DOWN together in one atomic frame
  auto p1 = build_touch_frame_packet({
    wire_frame_spec_t {
      velvet_multitouch::frame_kind_e::transition,
      1,
      1,
      100,
      {
        {1, velvet_multitouch::contact_state_down, 0, 0.1f, 0.5f, 0.8f, 0.f, 0.f},
        {2, velvet_multitouch::contact_state_down, 0, 0.7f, 0.5f, 0.8f, 0.f, 0.f},
      },
    },
  });
  input::passthrough(stream_input, std::move(p1));
  input::testing::process_queued_messages(stream_input);

  ASSERT_EQ(mock_env().calls.size(), 1U);
  ASSERT_EQ(mock_env().calls[0].pointers.size(), 2U);
  EXPECT_EQ(mock_env().calls[0].pointers[0].touchInfo.pointerInfo.ptPixelLocation.x, 100);
  EXPECT_EQ(mock_env().calls[0].pointers[1].touchInfo.pointerInfo.ptPixelLocation.x, 700);
  EXPECT_EQ(mock_env().calls[0].pointers[0].touchInfo.pointerInfo.dwTime, 0U);
  EXPECT_EQ(mock_env().calls[0].pointers[0].touchInfo.pointerInfo.PerformanceCount, 0ULL);

  // Lift pointer 2 while pointer 1 stays down, moving pointer 2 from x=700 to x=780 right on UP
  auto p2 = build_touch_frame_packet({
    wire_frame_spec_t {
      velvet_multitouch::frame_kind_e::transition,
      2,
      2,
      200,
      {
        {1, velvet_multitouch::contact_state_move, 0, 0.15f, 0.5f, 0.8f, 0.f, 0.f},
        {2, velvet_multitouch::contact_state_up, 0, 0.78f, 0.5f, 0.f, 0.f, 0.f},
      },
    },
  });
  input::passthrough(stream_input, std::move(p2));
  input::testing::process_queued_messages(stream_input);

  // Expect two atomic calls: pre-release MOVE update to x=780 while INCONTACT, then UP at x=780!
  ASSERT_EQ(mock_env().calls.size(), 3U);
  const auto &pre_up = mock_env().calls[1].pointers;
  ASSERT_EQ(pre_up.size(), 2U);
  EXPECT_EQ(pre_up[1].touchInfo.pointerInfo.pointerId, 2U);
  EXPECT_EQ(pre_up[1].touchInfo.pointerInfo.ptPixelLocation.x, 780);
  EXPECT_NE(pre_up[1].touchInfo.pointerInfo.pointerFlags & POINTER_FLAG_INCONTACT, 0U);

  const auto &up_call = mock_env().calls[2].pointers;
  ASSERT_EQ(up_call.size(), 2U);
  EXPECT_EQ(up_call[1].touchInfo.pointerInfo.ptPixelLocation.x, 780);
  EXPECT_NE(up_call[1].touchInfo.pointerInfo.pointerFlags & POINTER_FLAG_UP, 0U);
}

TEST_F(VelvetMultiTouchWindowsTest, OverloadDropsMoveUnitsWhilePreservingTransitionsAndCancels) {
  auto session_mail = std::make_shared<safe::mail_raw_t>();
  auto stream_input = input::alloc(session_mail, "overload-client");
  ASSERT_NE(stream_input, nullptr);
  input::testing::set_input_task_sink([](std::shared_ptr<input::input_t>) {});
  session_mail->event<input::touch_port_t>(mail::touch_port)->raise(make_touch_port(1000, 500));

  std::uint32_t seq = 1;
  input::passthrough(
    stream_input,
    build_touch_frame_packet({
      wire_frame_spec_t {
        velvet_multitouch::frame_kind_e::transition,
        seq++,
        1,
        0,
        {{1, velvet_multitouch::contact_state_down, 0, 0.1f, 0.5f, 1.f, 0.f, 0.f}},
      },
    })
  );

  // Flood queue past max_queued_packets with MOVE frames, then enqueue a CANCEL_ALL transition
  for (std::size_t i = 0; i < velvet_multitouch::max_queued_packets + 10; ++i) {
    input::passthrough(
      stream_input,
      build_touch_frame_packet({
        wire_frame_spec_t {
          velvet_multitouch::frame_kind_e::move,
          seq++,
          1,
          0,
          {{1, velvet_multitouch::contact_state_move, 0, 0.2f, 0.5f, 1.f, 0.f, 0.f}},
        },
      })
    );
  }

  input::passthrough(
    stream_input,
    build_touch_frame_packet({
      wire_frame_spec_t {
        velvet_multitouch::frame_kind_e::cancel_all,
        seq++,
        2,
        0,
        {},
      },
    })
  );

  EXPECT_LE(input::testing::queued_input_packet_count(stream_input), velvet_multitouch::max_queued_packets);

  while (input::testing::queued_input_packet_count(stream_input) > 0) {
    input::testing::process_queued_messages(stream_input);
  }

  ASSERT_FALSE(mock_env().calls.empty());
  const auto &last = mock_env().calls.back().pointers;
  ASSERT_EQ(last.size(), 1U);
  EXPECT_NE(last[0].touchInfo.pointerInfo.pointerFlags & POINTER_FLAG_CANCELED, 0U);
}

TEST_F(VelvetMultiTouchWindowsTest, RecoversAfterInjectionFailureAndHandlesRepeatCancelConcurrency) {
  struct ScopedTaskPool {
    bool started {false};

    ScopedTaskPool() {
      if (!task_pool.running()) {
        task_pool.start(1);
        started = true;
      }
    }

    ~ScopedTaskPool() {
      if (started) {
        task_pool.stop();
        task_pool.join();
      }
    }
  } scoped_task_pool;

  auto session_mail = std::make_shared<safe::mail_raw_t>();
  auto stream_input = input::alloc(session_mail, "recovery-client");
  ASSERT_NE(stream_input, nullptr);
  input::testing::set_input_task_sink([](std::shared_ptr<input::input_t>) {});

  const auto viewport = make_touch_port(1000, 500);
  session_mail->event<input::touch_port_t>(mail::touch_port)->raise(viewport);

  // Fail twice (initial + desktop-retry) -> device destroyed & recreated cleanly on next frame
  {
    auto &env = mock_env();
    std::lock_guard lock {env.mutex};
    env.fail_next_injections = 2;
  }

  auto *client_ctx = input::testing::client_context(stream_input);
  platf::touch_frame_t f1;
  f1.sequence = 1;
  f1.generation = 1;
  f1.contacts.push_back(platf::touch_frame_contact_t {1, velvet_multitouch::contact_state_down, velvet_multitouch::rotation_unknown, 0.3f, 0.3f, 1.f, 0.f, 0.f});
  platf::touch_frame_update(client_ctx, viewport, f1);

  EXPECT_EQ(mock_env().create_count, 1);
  EXPECT_EQ(mock_env().destroy_count, 1);

  platf::touch_frame_t f2 = f1;
  f2.sequence = 2;
  f2.generation = 2;
  platf::touch_frame_update(client_ctx, viewport, f2);
  EXPECT_EQ(mock_env().create_count, 2);

  // Let repeat timer run (>= 50ms while held down), then race cancel_all + teardown safely
  std::size_t observed_calls = 0;
  for (int i = 0; i < 50; ++i) {
    {
      auto &env = mock_env();
      std::lock_guard lock {env.mutex};
      observed_calls = env.calls.size();
    }
    if (observed_calls >= 2U) {
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  EXPECT_GE(observed_calls, 2U);

  platf::touch_frame_t cancel_frame;
  cancel_frame.cancel_all = true;
  cancel_frame.sequence = 3;
  cancel_frame.generation = 3;
  platf::touch_frame_update(client_ctx, viewport, cancel_frame);
}
#endif
