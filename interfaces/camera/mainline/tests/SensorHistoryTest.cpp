/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#include <gtest/gtest.h>

#include "session/SensorHistory.h"

namespace aidl::android::hardware::camera::mainline {
namespace {

constexpr int64_t kFrame = 33;
constexpr int64_t kReadout = 30;

SensorHistory::State Lines(int32_t lines, int64_t frame_ns = kFrame) {
    return {.exposure_lines = lines, .frame_duration_ns = frame_ns};
}

TEST(SensorHistoryTest, TakesTwoFrames) {
    SensorHistory history;
    history.Start(Lines(1));
    EXPECT_EQ(history.Frame(0, 100, kReadout).exposure_lines, 1);
    // While the frame that ends at 133 is read out.
    history.Set(Lines(2), 105);
    EXPECT_EQ(history.Frame(1, 133, kReadout).exposure_lines, 1);
    EXPECT_EQ(history.Frame(2, 166, kReadout).exposure_lines, 1);
    EXPECT_EQ(history.Frame(3, 199, kReadout).exposure_lines, 2);
}

TEST(SensorHistoryTest, KeepsOrder) {
    SensorHistory history;
    history.Start(Lines(1));
    for (int32_t i = 1; i < 100; ++i) history.Set(Lines(i), 1000 + i * kFrame);
    EXPECT_EQ(history.Frame(0, 1000 + 98 * kFrame, kReadout).exposure_lines, 96);
    // Frames were lost in between.
    EXPECT_EQ(history.Frame(5, 9000, kReadout).exposure_lines, 99);
}

TEST(SensorHistoryTest, LostFrame) {
    SensorHistory history;
    history.Start(Lines(1));
    history.Frame(0, 100, kReadout);
    history.Set(Lines(2), 105);
    // The frames until 133 and 166 are missing.
    EXPECT_EQ(history.Frame(1, 199, kReadout).exposure_lines, 2);
}

TEST(SensorHistoryTest, FrameLengthChange) {
    SensorHistory history;
    history.Start(Lines(1, 100));
    history.Frame(0, 100, kReadout);
    history.Set(Lines(1), 110);
    // The last long frame, frames are short from here on.
    EXPECT_EQ(history.Frame(1, 200, kReadout).frame_duration_ns, 100);
    EXPECT_EQ(history.Frame(2, 233, kReadout).frame_duration_ns, kFrame);
}

}  // namespace
}  // namespace aidl::android::hardware::camera::mainline
