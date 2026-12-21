/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#include <linux/videodev2.h>

#include <cmath>
#include <cstdlib>

#include <gtest/gtest.h>
#include <system/camera_metadata.h>

#include "isp/Autofocus.h"
#include "tests/FakeVideoDevice.h"

namespace aidl::android::hardware::camera::mainline {
namespace {

constexpr int64_t kInterval = 33'333'333;

I420Image Pattern(int32_t width, int32_t height, int period, int contrast) {
    I420Image image;
    image.Resize(width, height);
    for (int32_t y = 0; y < height; ++y) {
        for (int32_t x = 0; x < width; ++x) {
            const bool on = ((x / period) + (y / period)) % 2 == 0;
            image.y()[y * image.y_stride() + x] = static_cast<uint8_t>(128 + (on ? contrast : -contrast));
        }
    }
    return image;
}

TEST(FocusMeasureTest, SharpBeatsBlurred) {
    const Rect all = {0, 0, 1440, 1080};
    const double sharp = FocusMeasure(Pattern(1440, 1080, 8, 60), all);
    const double soft = FocusMeasure(Pattern(1440, 1080, 8, 10), all);
    const double flat = FocusMeasure(Pattern(1440, 1080, 8, 0), all);
    EXPECT_GT(sharp, 0.0);
    EXPECT_GT(sharp, 2 * soft);
    EXPECT_EQ(flat, 0.0);
    // A window outside the pattern's detail sees nothing.
    EXPECT_EQ(FocusMeasure(Pattern(1440, 1080, 8, 0), {100, 100, 400, 300}), 0.0);
    // Degenerate windows.
    EXPECT_EQ(FocusMeasure(Pattern(1440, 1080, 8, 60), {0, 0, 4, 4}), 0.0);
    EXPECT_EQ(FocusMeasure(Pattern(1440, 1080, 8, 60), {2000, 0, 100, 100}), 0.0);
}

class AutofocusTest : public ::testing::Test {
  protected:
    static FakeVideoDevice MakeLens() {
        FakeVideoDevice lens(FakeVideoDevice::UvcInfo("v4l-subdev1", "/sys/devices/test"), {});
        lens.controls()[V4L2_CID_FOCUS_ABSOLUTE] = 0;
        lens.ranges()[V4L2_CID_FOCUS_ABSOLUTE] = {0, 1023, 1, 0};
        return lens;
    }

    int32_t position() { return *lens_.GetControl(V4L2_CID_FOCUS_ABSOLUTE); }

    // Sharpness of the simulated scene with the lens at `position`.
    double Sharpness(int32_t position) const {
        if (flat_) return 0.01;
        const double d = (position - peak_) / 60.0;
        return detail_ * (0.002 + 0.02 * std::exp(-d * d));
    }

    // One request and its frame.
    void Frame(uint8_t mode, uint8_t trigger = ANDROID_CONTROL_AF_TRIGGER_IDLE,
               float distance = 0.0f, const Autofocus::SceneHint& scene = {},
               double sharpness_scale = 1.0) {
        now_ += kInterval;
        af_.Apply({.mode = mode, .trigger = trigger, .distance = distance, .region = region_},
                  now_);
        af_.Update(Sharpness(position()) * sharpness_scale, now_, kInterval, now_, std::nullopt,
                   scene);
    }

    // Frames until the scan ends; false if it does not within `limit`.
    bool Settle(uint8_t mode, int limit = 200) {
        for (int i = 0; i < limit; ++i) {
            Frame(mode);
            if (!af_.moving()) return true;
        }
        return false;
    }

    FakeVideoDevice lens_ = MakeLens();
    Autofocus af_{&lens_, FocusRange{100, 600}};
    int64_t now_ = 1'000'000'000;
    int32_t peak_ = 230;
    bool flat_ = false;
    double detail_ = 1.0;
    Rect region_ = {0, 0, 100, 100};
};

TEST_F(AutofocusTest, NoLens) {
    Autofocus af(nullptr);
    EXPECT_FALSE(af.available());
    af.Apply({.mode = ANDROID_CONTROL_AF_MODE_AUTO, .trigger = ANDROID_CONTROL_AF_TRIGGER_START},
             0);
    af.Update(1.0, 0, kInterval, kInterval);
    EXPECT_EQ(af.state(), ANDROID_CONTROL_AF_STATE_INACTIVE);
    EXPECT_FALSE(af.moving());
}

TEST_F(AutofocusTest, AutoScansOnTrigger) {
    Frame(ANDROID_CONTROL_AF_MODE_AUTO);
    EXPECT_EQ(af_.state(), ANDROID_CONTROL_AF_STATE_INACTIVE);
    EXPECT_EQ(position(), 0);

    Frame(ANDROID_CONTROL_AF_MODE_AUTO, ANDROID_CONTROL_AF_TRIGGER_START);
    EXPECT_EQ(af_.state(), ANDROID_CONTROL_AF_STATE_ACTIVE_SCAN);
    EXPECT_TRUE(af_.moving());
    ASSERT_TRUE(Settle(ANDROID_CONTROL_AF_MODE_AUTO));
    EXPECT_EQ(af_.state(), ANDROID_CONTROL_AF_STATE_FOCUSED_LOCKED);
    EXPECT_NEAR(position(), peak_, 15);

    // Locked: a changed scene does not move the lens.
    peak_ = 500;
    for (int i = 0; i < 50; ++i) Frame(ANDROID_CONTROL_AF_MODE_AUTO);
    EXPECT_EQ(af_.state(), ANDROID_CONTROL_AF_STATE_FOCUSED_LOCKED);
    EXPECT_NEAR(position(), 230, 15);

    Frame(ANDROID_CONTROL_AF_MODE_AUTO, ANDROID_CONTROL_AF_TRIGGER_CANCEL);
    EXPECT_EQ(af_.state(), ANDROID_CONTROL_AF_STATE_INACTIVE);
}

TEST_F(AutofocusTest, ScanStopsPastThePeak) {
    peak_ = 120;
    Frame(ANDROID_CONTROL_AF_MODE_AUTO, ANDROID_CONTROL_AF_TRIGGER_START);
    int frames = 0;
    while (af_.moving() && frames < 200) {
        Frame(ANDROID_CONTROL_AF_MODE_AUTO);
        ++frames;
    }
    EXPECT_NEAR(position(), peak_, 15);
    // Far fewer than all coarse and fine positions, with two frames each.
    EXPECT_LT(frames, 2 * (Autofocus::kCoarseSteps / 2 + 2 * Autofocus::kFineSteps));
}

TEST_F(AutofocusTest, FaintPeakIsNotFocused) {
    detail_ = 0.02;
    Frame(ANDROID_CONTROL_AF_MODE_AUTO, ANDROID_CONTROL_AF_TRIGGER_START);
    ASSERT_TRUE(Settle(ANDROID_CONTROL_AF_MODE_AUTO));
    EXPECT_EQ(af_.state(), ANDROID_CONTROL_AF_STATE_NOT_FOCUSED_LOCKED);
    EXPECT_NEAR(af_.distance(), 1.0f, 0.05f);
}

TEST_F(AutofocusTest, FlatSceneIsNotFocused) {
    flat_ = true;
    Frame(ANDROID_CONTROL_AF_MODE_AUTO, ANDROID_CONTROL_AF_TRIGGER_START);
    ASSERT_TRUE(Settle(ANDROID_CONTROL_AF_MODE_AUTO));
    EXPECT_EQ(af_.state(), ANDROID_CONTROL_AF_STATE_NOT_FOCUSED_LOCKED);
    // About a metre.
    EXPECT_NEAR(af_.distance(), 1.0f, 0.05f);
}

TEST_F(AutofocusTest, ContinuousFollowsTheScene) {
    Frame(ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE);
    EXPECT_EQ(af_.state(), ANDROID_CONTROL_AF_STATE_PASSIVE_SCAN);
    ASSERT_TRUE(Settle(ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE));
    EXPECT_EQ(af_.state(), ANDROID_CONTROL_AF_STATE_PASSIVE_FOCUSED);
    EXPECT_NEAR(position(), 230, 15);

    // A steady scene stays put.
    for (int i = 0; i < 30; ++i) Frame(ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE);
    EXPECT_FALSE(af_.moving());

    // The scene changes and settles: scan again.
    peak_ = 450;
    bool scanned = false;
    for (int i = 0; i < 30 && !scanned; ++i) {
        Frame(ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE);
        scanned = af_.moving();
    }
    ASSERT_TRUE(scanned);
    ASSERT_TRUE(Settle(ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE));
    EXPECT_EQ(af_.state(), ANDROID_CONTROL_AF_STATE_PASSIVE_FOCUSED);
    EXPECT_NEAR(position(), 450, 15);
}

TEST_F(AutofocusTest, ContinuousLocksOnTrigger) {
    Frame(ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE);
    // Triggered while scanning: locks when the scan is done.
    Frame(ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE, ANDROID_CONTROL_AF_TRIGGER_START);
    EXPECT_EQ(af_.state(), ANDROID_CONTROL_AF_STATE_PASSIVE_SCAN);
    ASSERT_TRUE(Settle(ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE));
    EXPECT_EQ(af_.state(), ANDROID_CONTROL_AF_STATE_FOCUSED_LOCKED);

    // Locked: no rescan.
    peak_ = 500;
    for (int i = 0; i < 40; ++i) Frame(ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE);
    EXPECT_EQ(af_.state(), ANDROID_CONTROL_AF_STATE_FOCUSED_LOCKED);
    EXPECT_FALSE(af_.moving());

    // Cancel resumes continuous AF.
    Frame(ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE, ANDROID_CONTROL_AF_TRIGGER_CANCEL);
    EXPECT_EQ(af_.state(), ANDROID_CONTROL_AF_STATE_INACTIVE);
    Frame(ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE);
    EXPECT_EQ(af_.state(), ANDROID_CONTROL_AF_STATE_PASSIVE_SCAN);
    ASSERT_TRUE(Settle(ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE));
    EXPECT_EQ(af_.state(), ANDROID_CONTROL_AF_STATE_PASSIVE_FOCUSED);
    EXPECT_NEAR(position(), 500, 15);
}

TEST_F(AutofocusTest, ContinuousVideoLocksAtOnce) {
    Frame(ANDROID_CONTROL_AF_MODE_CONTINUOUS_VIDEO);
    Frame(ANDROID_CONTROL_AF_MODE_CONTINUOUS_VIDEO, ANDROID_CONTROL_AF_TRIGGER_START);
    EXPECT_EQ(af_.state(), ANDROID_CONTROL_AF_STATE_NOT_FOCUSED_LOCKED);
    EXPECT_FALSE(af_.moving());
}

TEST_F(AutofocusTest, RegionChangeRescans) {
    Frame(ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE);
    ASSERT_TRUE(Settle(ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE));
    region_ = {50, 50, 100, 100};
    Frame(ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE);
    EXPECT_EQ(af_.state(), ANDROID_CONTROL_AF_STATE_PASSIVE_SCAN);
    EXPECT_TRUE(af_.moving());
}

TEST_F(AutofocusTest, ManualFocus) {
    Frame(ANDROID_CONTROL_AF_MODE_OFF, ANDROID_CONTROL_AF_TRIGGER_IDLE, 0.0f);
    EXPECT_EQ(position(), 100);
    EXPECT_FLOAT_EQ(af_.distance(), 0.0f);
    Frame(ANDROID_CONTROL_AF_MODE_OFF, ANDROID_CONTROL_AF_TRIGGER_IDLE, Autofocus::kMacroDiopters);
    EXPECT_EQ(position(), 600);
    Frame(ANDROID_CONTROL_AF_MODE_OFF, ANDROID_CONTROL_AF_TRIGGER_IDLE, 5.0f);
    EXPECT_EQ(position(), 350);
    EXPECT_FLOAT_EQ(af_.distance(), 5.0f);
    EXPECT_EQ(af_.state(), ANDROID_CONTROL_AF_STATE_INACTIVE);
}

TEST_F(AutofocusTest, FramesBeforeTheMoveAreIgnored) {
    Frame(ANDROID_CONTROL_AF_MODE_AUTO, ANDROID_CONTROL_AF_TRIGGER_START);
    const int32_t first = position();
    // Frames that started before the lens settled do not count.
    now_ += 1'000'000;
    af_.Update(Sharpness(first), now_ - kInterval, kInterval, now_);
    EXPECT_EQ(position(), first);
}

TEST(AutofocusSettleTest, TunedSettleTime) {
    FakeVideoDevice lens(FakeVideoDevice::UvcInfo("v4l-subdev1", "/sys/devices/test"), {});
    lens.controls()[V4L2_CID_FOCUS_ABSOLUTE] = 0;
    lens.ranges()[V4L2_CID_FOCUS_ABSOLUTE] = {0, 1023, 1, 0};
    Autofocus af(&lens, FocusRange{100, 600}, 5'000'000);
    const int64_t moved = 1'000'000'000;
    af.Apply({.mode = ANDROID_CONTROL_AF_MODE_AUTO, .trigger = ANDROID_CONTROL_AF_TRIGGER_START},
             moved);
    const int32_t first = *lens.GetControl(V4L2_CID_FOCUS_ABSOLUTE);
    af.Update(0.01, moved + kInterval, kInterval, moved + kInterval, moved + 4'000'000);
    EXPECT_EQ(*lens.GetControl(V4L2_CID_FOCUS_ABSOLUTE), first);
    af.Update(0.01, moved + kInterval, kInterval, moved + kInterval, moved + 6'000'000);
    EXPECT_NE(*lens.GetControl(V4L2_CID_FOCUS_ABSOLUTE), first);
}

TEST_F(AutofocusTest, WindowExposedAfterTheLensSettled) {
    Frame(ANDROID_CONTROL_AF_MODE_AUTO, ANDROID_CONTROL_AF_TRIGGER_START);
    const int32_t first = position();
    const int64_t moved = now_;
    now_ += kInterval;
    // Exposed before the lens settled.
    af_.Update(Sharpness(first), now_, kInterval, now_, moved + 10'000'000);
    EXPECT_EQ(position(), first);
    // Within the frame right after the move, but once settled.
    af_.Update(Sharpness(first), now_, kInterval, now_, moved + 16'000'000);
    EXPECT_NE(position(), first);
}

TEST_F(AutofocusTest, CloseNoisySteadySubjectDoesNotRescan) {
    Autofocus::SceneHint scene;
    scene.ae_settled = true;
    scene.has_zones = true;
    scene.zones.fill(1.0);
    Frame(ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE, ANDROID_CONTROL_AF_TRIGGER_IDLE, 0.0f,
          scene);
    ASSERT_TRUE(Settle(ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE));
    ASSERT_EQ(af_.state(), ANDROID_CONTROL_AF_STATE_PASSIVE_FOCUSED);
    const int32_t focused = position();

    for (int i = 0; i < Autofocus::kRefFrames; ++i) {
        Frame(ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE, ANDROID_CONTROL_AF_TRIGGER_IDLE, 0.0f,
              scene);
    }
    const double jitter[] = {0.65, 1.25, 0.62, 1.30, 0.68, 1.15, 0.72, 0.60, 1.40, 0.66};
    for (int i = 0; i < 60; ++i) {
        Frame(ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE, ANDROID_CONTROL_AF_TRIGGER_IDLE, 0.0f,
              scene, jitter[i % 10]);
        EXPECT_FALSE(af_.moving()) << "frame " << i;
        EXPECT_EQ(position(), focused);
    }
}

TEST_F(AutofocusTest, SharpnessIncreaseDoesNotRescan) {
    Frame(ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE);
    ASSERT_TRUE(Settle(ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE));
    for (int i = 0; i < Autofocus::kRefFrames; ++i) {
        Frame(ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE);
    }
    for (int i = 0; i < 40; ++i) {
        Frame(ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE, ANDROID_CONTROL_AF_TRIGGER_IDLE, 0.0f,
              {}, 2.0);
        EXPECT_FALSE(af_.moving()) << "frame " << i;
    }
}

TEST_F(AutofocusTest, AeRampAfterFocusDoesNotRescan) {
    Frame(ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE);
    ASSERT_TRUE(Settle(ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE));
    for (int i = 0; i < Autofocus::kRefFrames; ++i) {
        Frame(ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE);
    }
    Autofocus::SceneHint unsettled;
    unsettled.ae_settled = false;
    for (int i = 0; i < 30; ++i) {
        Frame(ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE, ANDROID_CONTROL_AF_TRIGGER_IDLE, 0.0f,
              unsettled, 0.2);
        EXPECT_FALSE(af_.moving()) << "frame " << i;
    }
}

TEST_F(AutofocusTest, SmallRegionJitterDoesNotRescan) {
    region_ = {100, 100, 400, 400};
    Frame(ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE);
    ASSERT_TRUE(Settle(ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE));
    for (int i = 0; i < 10; ++i) {
        region_ = (i % 2 == 0) ? Rect{102, 99, 404, 396} : Rect{98, 101, 396, 404};
        Frame(ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE);
        EXPECT_FALSE(af_.moving()) << "frame " << i;
    }
}

TEST_F(AutofocusTest, HillClimbRefocusesWithoutDroppingToInfinity) {
    peak_ = 260;
    Frame(ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE);
    ASSERT_TRUE(Settle(ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE));
    ASSERT_NEAR(position(), 260, 15);
    for (int i = 0; i < 30; ++i) Frame(ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE);

    peak_ = 320;
    int32_t lowest = position();
    bool scanned = false;
    for (int i = 0; i < 30 && !scanned; ++i) {
        Frame(ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE);
        scanned = af_.moving();
        lowest = std::min(lowest, position());
    }
    ASSERT_TRUE(scanned);
    for (int i = 0; i < 100 && af_.moving(); ++i) {
        Frame(ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE);
        lowest = std::min(lowest, position());
    }
    EXPECT_FALSE(af_.moving());
    EXPECT_EQ(af_.state(), ANDROID_CONTROL_AF_STATE_PASSIVE_FOCUSED);
    EXPECT_NEAR(position(), 320, 15);
    EXPECT_GT(lowest, 150);
}

TEST_F(AutofocusTest, HillClimbEscalatesOnLargeDefocus) {
    peak_ = 200;
    Frame(ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE);
    ASSERT_TRUE(Settle(ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE));
    for (int i = 0; i < 30; ++i) Frame(ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE);

    peak_ = 520;
    bool scanned = false;
    for (int i = 0; i < 30 && !scanned; ++i) {
        Frame(ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE);
        scanned = af_.moving();
    }
    ASSERT_TRUE(scanned);
    ASSERT_TRUE(Settle(ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE));
    EXPECT_EQ(af_.state(), ANDROID_CONTROL_AF_STATE_PASSIVE_FOCUSED);
    EXPECT_NEAR(position(), 520, 15);
}

TEST_F(AutofocusTest, UnfocusedSceneRescansWhenDetailAppears) {
    flat_ = true;
    Frame(ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE);
    ASSERT_TRUE(Settle(ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE));
    EXPECT_EQ(af_.state(), ANDROID_CONTROL_AF_STATE_PASSIVE_UNFOCUSED);
    for (int i = 0; i < 30; ++i) Frame(ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE);

    flat_ = false;
    peak_ = 180;
    bool scanned = false;
    for (int i = 0; i < 30 && !scanned; ++i) {
        Frame(ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE);
        scanned = af_.moving();
    }
    ASSERT_TRUE(scanned);
    ASSERT_TRUE(Settle(ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE));
    EXPECT_EQ(af_.state(), ANDROID_CONTROL_AF_STATE_PASSIVE_FOCUSED);
    EXPECT_NEAR(position(), 180, 15);
}

TEST(AutofocusSettleTest, LargeMoveUsesLongerSettle) {
    FakeVideoDevice lens(FakeVideoDevice::UvcInfo("v4l-subdev1", "/sys/devices/test"), {});
    lens.controls()[V4L2_CID_FOCUS_ABSOLUTE] = 0;
    lens.ranges()[V4L2_CID_FOCUS_ABSOLUTE] = {0, 1023, 1, 0};
    Autofocus af(&lens, FocusRange{300, 800}, 6'000'000);
    const int64_t t0 = 1'000'000'000;
    af.Apply({.mode = ANDROID_CONTROL_AF_MODE_AUTO, .trigger = ANDROID_CONTROL_AF_TRIGGER_START},
             t0 + 1'000'000);
    const int32_t first = *lens.GetControl(V4L2_CID_FOCUS_ABSOLUTE);
    EXPECT_EQ(first, 250);
    af.Update(0.01, t0 + kInterval, kInterval, t0 + kInterval, t0 + 1'000'000 + 15'000'000);
    EXPECT_EQ(*lens.GetControl(V4L2_CID_FOCUS_ABSOLUTE), first);
    af.Update(0.01, t0 + kInterval, kInterval, t0 + kInterval, t0 + 1'000'000 + 31'000'000);
    EXPECT_NE(*lens.GetControl(V4L2_CID_FOCUS_ABSOLUTE), first);
}

TEST_F(AutofocusTest, AutoToContinuousKeepsFocusWithoutRescan) {
    Frame(ANDROID_CONTROL_AF_MODE_AUTO, ANDROID_CONTROL_AF_TRIGGER_START);
    ASSERT_TRUE(Settle(ANDROID_CONTROL_AF_MODE_AUTO));
    ASSERT_EQ(af_.state(), ANDROID_CONTROL_AF_STATE_FOCUSED_LOCKED);
    const int32_t focused = position();

    Frame(ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE);
    EXPECT_FALSE(af_.moving());
    EXPECT_EQ(af_.state(), ANDROID_CONTROL_AF_STATE_PASSIVE_FOCUSED);
    EXPECT_EQ(position(), focused);
}

TEST_F(AutofocusTest, RetapAtSameDepthHillClimbsWithoutDroppingToInfinity) {
    peak_ = 500;
    Frame(ANDROID_CONTROL_AF_MODE_AUTO, ANDROID_CONTROL_AF_TRIGGER_START);
    ASSERT_TRUE(Settle(ANDROID_CONTROL_AF_MODE_AUTO));
    ASSERT_EQ(af_.state(), ANDROID_CONTROL_AF_STATE_FOCUSED_LOCKED);
    ASSERT_NEAR(position(), 500, 15);

    region_ = {120, 120, 100, 100};
    int32_t lowest = position();
    Frame(ANDROID_CONTROL_AF_MODE_AUTO, ANDROID_CONTROL_AF_TRIGGER_START);
    lowest = std::min(lowest, position());
    for (int i = 0; i < 60 && af_.moving(); ++i) {
        Frame(ANDROID_CONTROL_AF_MODE_AUTO);
        lowest = std::min(lowest, position());
    }
    EXPECT_FALSE(af_.moving());
    EXPECT_EQ(af_.state(), ANDROID_CONTROL_AF_STATE_FOCUSED_LOCKED);
    EXPECT_NEAR(position(), 500, 15);
    EXPECT_GT(lowest, 400);
}

TEST_F(AutofocusTest, LowTextureHighContrastHandPeakIsFocused) {
    auto hand_sharpness = [](int32_t pos) {
        const double d = (pos - 250) / 60.0;
        return 0.000022 + 0.0036 * std::exp(-d * d);
    };
    now_ += kInterval;
    af_.Apply({.mode = ANDROID_CONTROL_AF_MODE_AUTO,
               .trigger = ANDROID_CONTROL_AF_TRIGGER_START,
               .region = region_},
              now_);
    for (int i = 0; i < 200 && af_.moving(); ++i) {
        now_ += kInterval;
        af_.Apply({.mode = ANDROID_CONTROL_AF_MODE_AUTO, .region = region_}, now_);
        af_.Update(hand_sharpness(position()), now_, kInterval, now_);
    }
    EXPECT_FALSE(af_.moving());
    EXPECT_EQ(af_.state(), ANDROID_CONTROL_AF_STATE_FOCUSED_LOCKED);
    EXPECT_NEAR(position(), 250, 15);
}

TEST_F(AutofocusTest, WallBleedLowContrastPeakIsNotFocused) {
    auto wall_sharpness = [](int32_t pos) {
        const double d = (pos - 250) / 60.0;
        return 0.0023 + 0.00074 * std::exp(-d * d);
    };
    now_ += kInterval;
    af_.Apply({.mode = ANDROID_CONTROL_AF_MODE_AUTO,
               .trigger = ANDROID_CONTROL_AF_TRIGGER_START,
               .region = region_},
              now_);
    for (int i = 0; i < 200 && af_.moving(); ++i) {
        now_ += kInterval;
        af_.Apply({.mode = ANDROID_CONTROL_AF_MODE_AUTO, .region = region_}, now_);
        af_.Update(wall_sharpness(position()), now_, kInterval, now_);
    }
    EXPECT_FALSE(af_.moving());
    EXPECT_EQ(af_.state(), ANDROID_CONTROL_AF_STATE_NOT_FOCUSED_LOCKED);
    EXPECT_NEAR(af_.distance(), 1.0f, 0.05f);
}

TEST_F(AutofocusTest, FullSweepStartsFromCloserEnd) {
    Frame(ANDROID_CONTROL_AF_MODE_OFF, ANDROID_CONTROL_AF_TRIGGER_IDLE, Autofocus::kMacroDiopters);
    EXPECT_EQ(position(), 600);
    Frame(ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE);
    EXPECT_EQ(af_.state(), ANDROID_CONTROL_AF_STATE_PASSIVE_SCAN);
    EXPECT_EQ(position(), 650);
}

TEST_F(AutofocusTest, DimCloseRangeStrongContrastPeakIsFocused) {
    auto dim_sharpness = [](int32_t pos) {
        const double d = (pos - 390) / 60.0;
        return 0.00018 + 0.0011 * std::exp(-d * d);
    };
    now_ += kInterval;
    af_.Apply({.mode = ANDROID_CONTROL_AF_MODE_AUTO,
               .trigger = ANDROID_CONTROL_AF_TRIGGER_START,
               .region = region_},
              now_);
    for (int i = 0; i < 200 && af_.moving(); ++i) {
        now_ += kInterval;
        af_.Apply({.mode = ANDROID_CONTROL_AF_MODE_AUTO, .region = region_}, now_);
        af_.Update(dim_sharpness(position()), now_, kInterval, now_);
    }
    EXPECT_FALSE(af_.moving());
    EXPECT_EQ(af_.state(), ANDROID_CONTROL_AF_STATE_FOCUSED_LOCKED);
    EXPECT_NEAR(position(), 390, 15);
}

TEST_F(AutofocusTest, DimCloseRangeRetapStaysAtPeakWithoutEscalating) {
    auto dim_sharpness = [](int32_t pos) {
        const double d = (pos - 390) / 60.0;
        return 0.00018 + 0.0011 * std::exp(-d * d);
    };
    now_ += kInterval;
    af_.Apply({.mode = ANDROID_CONTROL_AF_MODE_AUTO,
               .trigger = ANDROID_CONTROL_AF_TRIGGER_START,
               .region = region_},
              now_);
    for (int i = 0; i < 200 && af_.moving(); ++i) {
        now_ += kInterval;
        af_.Apply({.mode = ANDROID_CONTROL_AF_MODE_AUTO, .region = region_}, now_);
        af_.Update(dim_sharpness(position()), now_, kInterval, now_);
    }
    ASSERT_EQ(af_.state(), ANDROID_CONTROL_AF_STATE_FOCUSED_LOCKED);
    ASSERT_NEAR(position(), 390, 15);

    region_ = {120, 120, 100, 100};
    int32_t lowest = position();
    now_ += kInterval;
    af_.Apply({.mode = ANDROID_CONTROL_AF_MODE_AUTO,
               .trigger = ANDROID_CONTROL_AF_TRIGGER_START,
               .region = region_},
              now_);
    lowest = std::min(lowest, position());
    for (int i = 0; i < 60 && af_.moving(); ++i) {
        now_ += kInterval;
        af_.Apply({.mode = ANDROID_CONTROL_AF_MODE_AUTO, .region = region_}, now_);
        af_.Update(dim_sharpness(position()), now_, kInterval, now_);
        lowest = std::min(lowest, position());
    }
    EXPECT_FALSE(af_.moving());
    EXPECT_EQ(af_.state(), ANDROID_CONTROL_AF_STATE_FOCUSED_LOCKED);
    EXPECT_NEAR(position(), 390, 15);
    EXPECT_GT(lowest, 300);
}

TEST_F(AutofocusTest, ParkReturnsLensToMinimum) {
    Frame(ANDROID_CONTROL_AF_MODE_OFF, ANDROID_CONTROL_AF_TRIGGER_IDLE, 4.0f);
    ASSERT_GT(position(), 0);
    af_.Park();
    EXPECT_EQ(position(), 0);
    EXPECT_FALSE(af_.moving());
}

TEST_F(AutofocusTest, DimCloseRangeHillClimbTracksSmallShift) {
    int32_t center = 350;
    auto dim_sharpness = [&](int32_t pos) {
        const double d = (pos - center) / 60.0;
        return 0.00018 + 0.0011 * std::exp(-d * d);
    };
    now_ += kInterval;
    af_.Apply({.mode = ANDROID_CONTROL_AF_MODE_AUTO,
               .trigger = ANDROID_CONTROL_AF_TRIGGER_START,
               .region = region_},
              now_);
    for (int i = 0; i < 200 && af_.moving(); ++i) {
        now_ += kInterval;
        af_.Apply({.mode = ANDROID_CONTROL_AF_MODE_AUTO, .region = region_}, now_);
        af_.Update(dim_sharpness(position()), now_, kInterval, now_);
    }
    ASSERT_EQ(af_.state(), ANDROID_CONTROL_AF_STATE_FOCUSED_LOCKED);
    ASSERT_NEAR(position(), 350, 15);

    center = 410;
    int32_t lowest = position();
    now_ += kInterval;
    af_.Apply({.mode = ANDROID_CONTROL_AF_MODE_AUTO,
               .trigger = ANDROID_CONTROL_AF_TRIGGER_START,
               .region = region_},
              now_);
    lowest = std::min(lowest, position());
    for (int i = 0; i < 60 && af_.moving(); ++i) {
        now_ += kInterval;
        af_.Apply({.mode = ANDROID_CONTROL_AF_MODE_AUTO, .region = region_}, now_);
        af_.Update(dim_sharpness(position()), now_, kInterval, now_);
        lowest = std::min(lowest, position());
    }
    EXPECT_FALSE(af_.moving());
    EXPECT_EQ(af_.state(), ANDROID_CONTROL_AF_STATE_FOCUSED_LOCKED);
    EXPECT_NEAR(position(), 410, 15);
    EXPECT_GT(lowest, 280);
}

}  // namespace
}  // namespace aidl::android::hardware::camera::mainline
