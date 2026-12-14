/**
 * @file tests/unit/test_duo_display_mode.cpp
 * @brief Unit tests for Duo decoupled manual resolution/refresh-rate parsing and config hot-reload.
 */

#include "../tests_common.h"

#include "src/config.h"

#ifdef _WIN32
  #include "src/platform/windows/display.h"
#endif

namespace {

  class DuoDisplayModeTest: public ::testing::Test {
  protected:
    void SetUp() override {
      orig_dd_ = config::video.dd;
    }

    void TearDown() override {
      config::video.dd = orig_dd_;
    }

    config::video_t::dd_t orig_dd_ {};
  };

}  // namespace

#ifdef _WIN32
TEST_F(DuoDisplayModeTest, ParsesStandardAndCustomResolutionsAndRejectsInvalid) {
  UINT w = 0;
  UINT h = 0;

  ASSERT_TRUE(platf::dxgi::parse_duo_resolution("1920x1080", w, h));
  EXPECT_EQ(w, 1920U);
  EXPECT_EQ(h, 1080U);

  ASSERT_TRUE(platf::dxgi::parse_duo_resolution("  2370 X 1080  ", w, h));
  EXPECT_EQ(w, 2370U);
  EXPECT_EQ(h, 1080U);

  ASSERT_TRUE(platf::dxgi::parse_duo_resolution("320x200", w, h));
  ASSERT_TRUE(platf::dxgi::parse_duo_resolution("15360x8640", w, h));

  EXPECT_FALSE(platf::dxgi::parse_duo_resolution("", w, h));
  EXPECT_FALSE(platf::dxgi::parse_duo_resolution("1920", w, h));
  EXPECT_FALSE(platf::dxgi::parse_duo_resolution("1920x1080px", w, h));
  EXPECT_FALSE(platf::dxgi::parse_duo_resolution("319x1080", w, h));
  EXPECT_FALSE(platf::dxgi::parse_duo_resolution("1920x199", w, h));
  EXPECT_FALSE(platf::dxgi::parse_duo_resolution("15361x8640", w, h));
}

TEST_F(DuoDisplayModeTest, ParsesIntegerDecimalAndRejectsInvalidRefreshRates) {
  UINT fps = 0;

  ASSERT_TRUE(platf::dxgi::parse_duo_refresh_rate("60", fps));
  EXPECT_EQ(fps, 60U);

  ASSERT_TRUE(platf::dxgi::parse_duo_refresh_rate(" 120 ", fps));
  EXPECT_EQ(fps, 120U);

  ASSERT_TRUE(platf::dxgi::parse_duo_refresh_rate("59.94", fps));
  EXPECT_EQ(fps, 60U);

  ASSERT_TRUE(platf::dxgi::parse_duo_refresh_rate("59.4", fps));
  EXPECT_EQ(fps, 59U);

  ASSERT_TRUE(platf::dxgi::parse_duo_refresh_rate("15", fps));
  ASSERT_TRUE(platf::dxgi::parse_duo_refresh_rate("480", fps));

  EXPECT_FALSE(platf::dxgi::parse_duo_refresh_rate("", fps));
  EXPECT_FALSE(platf::dxgi::parse_duo_refresh_rate("14", fps));
  EXPECT_FALSE(platf::dxgi::parse_duo_refresh_rate("481", fps));
  EXPECT_FALSE(platf::dxgi::parse_duo_refresh_rate("60Hz", fps));
  EXPECT_FALSE(platf::dxgi::parse_duo_refresh_rate("60.", fps));
  EXPECT_FALSE(platf::dxgi::parse_duo_refresh_rate(".5", fps));
  EXPECT_FALSE(platf::dxgi::parse_duo_refresh_rate("-60", fps));
}
#endif

TEST_F(DuoDisplayModeTest, HotReloadsDisplayDeviceModeConfigWithAutoDefaults) {
  const auto manual_vars = config::parse_config(
    "dd_resolution_option = manual\n"
    "dd_manual_resolution = 2370x1080\n"
    "dd_refresh_rate_option = manual\n"
    "dd_manual_refresh_rate = 120\n"
  );
  config::apply_dd_display_mode_vars(manual_vars);

  EXPECT_EQ(config::video.dd.resolution_option, config::video_t::dd_t::resolution_option_e::manual);
  EXPECT_EQ(config::video.dd.manual_resolution, "2370x1080");
  EXPECT_EQ(config::video.dd.refresh_rate_option, config::video_t::dd_t::refresh_rate_option_e::manual);
  EXPECT_EQ(config::video.dd.manual_refresh_rate, "120");

#ifdef _WIN32
  UINT w = 0;
  UINT h = 0;
  UINT fps = 0;
  ASSERT_TRUE(platf::dxgi::get_duo_manual_resolution(w, h));
  EXPECT_EQ(w, 2370U);
  EXPECT_EQ(h, 1080U);
  ASSERT_TRUE(platf::dxgi::get_duo_manual_refresh_rate(fps));
  EXPECT_EQ(fps, 120U);
#endif

  // Omitted options (removed by Web UI when toggled to 'auto' default) must revert to automatic
  const auto client_follow_vars = config::parse_config(
    "dd_manual_resolution = 2370x1080\n"
    "dd_manual_refresh_rate = 120\n"
  );
  config::apply_dd_display_mode_vars(client_follow_vars);

  EXPECT_EQ(config::video.dd.resolution_option, config::video_t::dd_t::resolution_option_e::automatic);
  EXPECT_EQ(config::video.dd.manual_resolution, "2370x1080");
  EXPECT_EQ(config::video.dd.refresh_rate_option, config::video_t::dd_t::refresh_rate_option_e::automatic);
  EXPECT_EQ(config::video.dd.manual_refresh_rate, "120");

#ifdef _WIN32
  EXPECT_FALSE(platf::dxgi::get_duo_manual_resolution(w, h));
  EXPECT_FALSE(platf::dxgi::get_duo_manual_refresh_rate(fps));
#endif
}
