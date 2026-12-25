/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#include <algorithm>
#include <cmath>
#include <cstring>

#include <gtest/gtest.h>

#include "convert/ViewMatch.h"

namespace aidl::android::hardware::camera::mainline {
namespace {

// Boxes in front of a gradient, `x` and `y` pixels from where they usually are.
I420Image Scene(int32_t x, int32_t y, double brightness) {
    I420Image image;
    image.Resize(640, 480);
    const Rect boxes[] = {{100, 80, 120, 60}, {300, 200, 60, 180}, {420, 100, 150, 90},
                          {150, 300, 100, 70}};
    for (int32_t row = 0; row < 480; ++row) {
        for (int32_t column = 0; column < 640; ++column) {
            double value = 60.0 + column / 10.0;
            for (const Rect& box : boxes) {
                if (column - x >= box.x && column - x < box.x + box.width && row - y >= box.y &&
                    row - y < box.y + box.height) {
                    value = 150.0 + box.x / 10.0;
                }
            }
            image.y()[row * image.y_stride() + column] =
                    static_cast<uint8_t>(std::clamp(value * brightness, 0.0, 255.0));
        }
    }
    return image;
}

constexpr Rect kAll = {0, 0, 640, 480};

TEST(ViewMatchTest, FindsShift) {
    const auto a = SketchView(Scene(0, 0, 1.0), kAll);
    // Not as bright.
    const auto b = SketchView(Scene(20, -14, 0.8), kAll);
    const auto shift = MatchViews(a, b);
    ASSERT_TRUE(shift.has_value());
    EXPECT_NEAR(shift->x, 20.0 / 640, 0.003);
    EXPECT_NEAR(shift->y, -14.0 / 480, 0.003);
    const auto none = MatchViews(a, a);
    ASSERT_TRUE(none.has_value());
    EXPECT_NEAR(none->x, 0.0, 1e-3);
    EXPECT_NEAR(none->y, 0.0, 1e-3);
}

TEST(ViewMatchTest, OfRegion) {
    const auto a = SketchView(Scene(0, 0, 1.0), {60, 40, 480, 360});
    const auto b = SketchView(Scene(0, 0, 1.0), {48, 40, 480, 360});
    const auto shift = MatchViews(a, b);
    ASSERT_TRUE(shift.has_value());
    EXPECT_NEAR(shift->x, 12.0 / 480, 0.003);
    EXPECT_NEAR(shift->y, 0.0, 0.003);
}

TEST(ViewMatchTest, NothingInCommon) {
    I420Image flat;
    flat.Resize(640, 480);
    memset(flat.y(), 90, 640 * 480);
    const auto a = SketchView(Scene(0, 0, 1.0), kAll);
    EXPECT_FALSE(MatchViews(a, SketchView(flat, kAll)).has_value());
    // Too far.
    EXPECT_FALSE(MatchViews(a, SketchView(Scene(200, 120, 1.0), kAll)).has_value());
    EXPECT_TRUE(SketchView(flat, {0, 0, 64, 48}).edges.empty());
    EXPECT_FALSE(MatchViews(a, {}).has_value());
}

}  // namespace
}  // namespace aidl::android::hardware::camera::mainline
