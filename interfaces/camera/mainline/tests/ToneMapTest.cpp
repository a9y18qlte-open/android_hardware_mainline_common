/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#include <optional>

#include <gtest/gtest.h>

#include "isp/Isp3A.h"
#include "isp/SoftIsp.h"
#include "isp/ToneMap.h"

namespace aidl::android::hardware::camera::mainline {
namespace {

constexpr NoiseModel kNoise = {.shot = 1.7e-4, .read = 1e-7};

IspStats Zones(double dark, double bright, int bright_zones) {
    IspStats stats;
    stats.valid = true;
    const int zones = IspStats::kZoneColumns * IspStats::kZoneRows;
    for (int i = 0; i < zones; ++i) {
        const double level = i < bright_zones ? bright : dark;
        stats.zones.push_back({level, level, level, 0.0});
        stats.red += level / zones;
    }
    stats.green = stats.blue = stats.red;
    return stats;
}

TEST(ToneMapTest, LiftGain) {
    EXPECT_DOUBLE_EQ(LiftGain(0.3, 1.0), 1.0);
    EXPECT_DOUBLE_EQ(LiftGain(0.0, 4.0), 4.0);
    EXPECT_DOUBLE_EQ(LiftGain(1.0, 4.0), 1.0);
    // Brighter stays brighter.
    double last = -1.0;
    for (int i = 0; i <= 1000; ++i) {
        const double level = i / 1000.0 * LiftGain(i / 1000.0, kMaxShadowLift);
        EXPECT_GT(level, last);
        last = level;
    }
}

TEST(ToneMapTest, WantedShadowLift) {
    const auto lift = [](const IspStats& stats, double digital = 1.0, double analogue = 1.0) {
        return WantedShadowLift(stats, 1.0, 1.0, digital, analogue, kNoise);
    };
    EXPECT_DOUBLE_EQ(lift({}), 1.0);
    EXPECT_DOUBLE_EQ(lift(Zones(0.18, 0.18, 0)), 1.0);
    // A window in a dark room.
    EXPECT_NEAR(lift(Zones(0.02, 0.9, 40)), 2.75, 0.01);
    EXPECT_DOUBLE_EQ(lift(Zones(0.001, 0.9, 40)), kMaxShadowLift);
    // Noise is worse than darkness.
    const double noisy = lift(Zones(0.002, 0.1, 40), 4.0, 16.0);
    EXPECT_LT(noisy, 3.0);
    EXPECT_GE(noisy, 1.0);
    EXPECT_LE(lift(Zones(0.002, 0.1, 40), 4.0, 32.0), noisy);
}

TEST(ToneMapTest, CurveLift) {
    constexpr NoiseModel kQuiet = {.shot = 3.6e-5, .read = 8e-9};
    EXPECT_DOUBLE_EQ(CurveLift(1.0, 1.0, kQuiet), 1.0);
    EXPECT_LT(CurveLift(5.0, 1.0, kQuiet), 1.8);
    EXPECT_DOUBLE_EQ(CurveLift(5.0, 24.0, kQuiet), 5.0);
}

TEST(ToneMapTest, ToneCurve) {
    EXPECT_DOUBLE_EQ(ToneCurve(0.1, 0.0, {}, 1.0), ToneCurve(0.1, 0.0));
    EXPECT_GT(ToneCurve(0.02, 0.0, {}, 4.0), ToneCurve(0.05, 0.0));
    EXPECT_NEAR(ToneCurve(1.0, 0.0, {}, 4.0), 1.0, 1e-9);
    // An app's curve is what it says.
    EXPECT_DOUBLE_EQ(ToneCurve(0.1, 0.0, {0.0f, 0.0f, 1.0f, 1.0f}, 4.0),
                     ToneCurve(0.1, 0.0, {0.0f, 0.0f, 1.0f, 1.0f}));
}

TEST(Isp3AShadowLiftTest, FollowsTheScene) {
    Isp3A isp_3a(nullptr, {}, {}, kNoise);
    const IspStats window = Zones(0.02, 0.7, 45);
    double last = 1.0;
    for (int i = 0; i < 60; ++i) {
        isp_3a.Update(window);
        const double lift = isp_3a.params().shadow_lift;
        // Smoothly.
        EXPECT_LE(lift / last, 1.12);
        EXPECT_GE(lift / last, 0.88);
        last = lift;
    }
    EXPECT_GT(last, 2.0);

    // The AE lock holds it.
    isp_3a.SetLocks(/*ae=*/true, /*awb=*/false);
    for (int i = 0; i < 10; ++i) isp_3a.Update(Zones(0.18, 0.18, 0));
    EXPECT_DOUBLE_EQ(isp_3a.params().shadow_lift, last);
    isp_3a.SetLocks(false, false);

    // The flash lights the shadows.
    isp_3a.BeginFlash(std::nullopt);
    EXPECT_DOUBLE_EQ(isp_3a.params().shadow_lift, 1.0);
    isp_3a.EndFlash(std::nullopt);
    EXPECT_DOUBLE_EQ(isp_3a.params().shadow_lift, last);

    for (int i = 0; i < 60; ++i) isp_3a.Update(Zones(0.18, 0.18, 0));
    EXPECT_LT(isp_3a.params().shadow_lift, 1.15);

    for (int i = 0; i < 60; ++i) isp_3a.Update(window);
    EXPECT_GT(isp_3a.params().shadow_lift, 2.0);
    isp_3a.SetManualExposure(true);
    EXPECT_DOUBLE_EQ(isp_3a.params().shadow_lift, 1.0);
}

}  // namespace
}  // namespace aidl::android::hardware::camera::mainline
