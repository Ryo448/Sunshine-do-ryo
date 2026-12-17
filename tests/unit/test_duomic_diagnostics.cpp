/**
 * @file tests/unit/test_duomic_diagnostics.cpp
 * @brief Regression coverage for microphone diagnostics timing and sequence accounting.
 */
// test includes
#include "../tests_common.h"

// local includes
#include <src/duomic_diagnostics.h>

TEST(DuomicDiagnosticsTest, ReportsDispositionsAndCarriesBridgeSequenceThroughEmptyWindows) {
  duomic::microphone_diagnostics_t diagnostic;
  EXPECT_FALSE(diagnostic.take(2000));
  diagnostic.on_arrival(5000);
  diagnostic.on_sequence(100);
  diagnostic.on_write(300);
  diagnostic.on_arrival(5020);
  diagnostic.on_sequence(101);
  ++diagnostic.counters.rate_limited;
  EXPECT_FALSE(diagnostic.take(5999));

  auto first = diagnostic.take(6000);
  ASSERT_TRUE(first);
  EXPECT_EQ(first->duration_ms, 1000U);
  EXPECT_EQ(first->received, 2U);
  EXPECT_EQ(first->written, 1U);
  EXPECT_EQ(first->rate_limited, 1U);
  EXPECT_EQ(first->first_sequence, 100);
  EXPECT_EQ(first->last_sequence, 101);
  EXPECT_EQ(first->max_arrival_gap_ms, 20U);
  EXPECT_EQ(first->arrival_age_ms, 980U);
  EXPECT_EQ(first->bridge_sequence, 300U);

  auto empty = diagnostic.take(7000);
  ASSERT_TRUE(empty);
  EXPECT_EQ(empty->received, 0U);
  EXPECT_EQ(empty->written, 0U);
  EXPECT_EQ(empty->rate_limited, 0U);
  EXPECT_EQ(empty->first_sequence, -1);
  EXPECT_EQ(empty->last_sequence, -1);
  EXPECT_EQ(empty->arrival_age_ms, 1980U);
  EXPECT_EQ(empty->bridge_sequence, 300U);
}

TEST(DuomicDiagnosticsTest, CountsForwardJumpsAcrossWrapAndDoesNotRewindOnALatePacket) {
  duomic::microphone_diagnostics_t diagnostic;
  diagnostic.on_arrival(0);
  diagnostic.on_sequence(0xffff);
  ASSERT_TRUE(diagnostic.take(1000));
  diagnostic.on_arrival(1020);
  diagnostic.on_sequence(2);
  diagnostic.on_arrival(1040);
  diagnostic.on_sequence(0);
  diagnostic.on_arrival(1060);
  diagnostic.on_sequence(3);
  auto partial = diagnostic.take(1100, true);
  ASSERT_TRUE(partial);
  EXPECT_EQ(partial->duration_ms, 100U);
  EXPECT_EQ(partial->received, 3U);
  EXPECT_EQ(partial->missing_in_jumps, 2U);
  EXPECT_EQ(partial->first_sequence, 2);
  EXPECT_EQ(partial->last_sequence, 3);
  EXPECT_EQ(partial->max_arrival_gap_ms, 1020U);
  EXPECT_FALSE(diagnostic.take(1100, true));
}
