/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#include <linux/videodev2.h>

#include <gtest/gtest.h>
#include <system/camera_metadata.h>

#include "isp/RawColor.h"

namespace aidl::android::hardware::camera::mainline {
namespace {

std::array<double, 3> Apply(const std::array<double, 9>& m, const std::array<double, 3>& v) {
    std::array<double, 3> result;
    for (int row = 0; row < 3; ++row) {
        result[row] = m[row * 3] * v[0] + m[row * 3 + 1] * v[1] + m[row * 3 + 2] * v[2];
    }
    return result;
}

TEST(RawColorTest, MapsWhite) {
    IspTuning tuning;
    EXPECT_FALSE(BuildRawColor(tuning).has_value());
    tuning.ccm = {1.6599f, -0.8015f, 0.1416f,  -0.3033f, 1.4939f,
                  -0.1906f, -0.0283f, -0.7995f, 1.8278f};
    EXPECT_FALSE(BuildRawColor(tuning).has_value());
    tuning.white_locus = {{0.47, 0.57}, {1.2, 0.22}};
    const auto color = BuildRawColor(tuning);
    ASSERT_TRUE(color.has_value());

    // Daylight looks like the first white point.
    const auto raw = Apply(color->color_transform, {0.9505, 1.0, 1.089});
    EXPECT_NEAR(raw[0], 0.47, 0.002);
    EXPECT_NEAR(raw[1], 1.0, 0.002);
    EXPECT_NEAR(raw[2], 0.57, 0.002);
    // Balanced white is the white of the D50 profile connection space.
    const auto xyz = Apply(color->forward_matrix, {1.0, 1.0, 1.0});
    EXPECT_NEAR(xyz[0], 0.9642, 0.002);
    EXPECT_NEAR(xyz[1], 1.0, 0.002);
    EXPECT_NEAR(xyz[2], 0.8251, 0.002);
}

TEST(RawColorTest, FilterArrangement) {
    EXPECT_EQ(ColorFilterArrangement(*GetBayerFormat(V4L2_PIX_FMT_SRGGB10P)),
              ANDROID_SENSOR_INFO_COLOR_FILTER_ARRANGEMENT_RGGB);
    EXPECT_EQ(ColorFilterArrangement(*GetBayerFormat(V4L2_PIX_FMT_SGRBG10P)),
              ANDROID_SENSOR_INFO_COLOR_FILTER_ARRANGEMENT_GRBG);
    EXPECT_EQ(ColorFilterArrangement(*GetBayerFormat(V4L2_PIX_FMT_SGBRG10P)),
              ANDROID_SENSOR_INFO_COLOR_FILTER_ARRANGEMENT_GBRG);
    EXPECT_EQ(ColorFilterArrangement(*GetBayerFormat(V4L2_PIX_FMT_SBGGR10P)),
              ANDROID_SENSOR_INFO_COLOR_FILTER_ARRANGEMENT_BGGR);
}

TEST(RawColorTest, ShadingMap) {
    LensShading shading;
    shading.columns = 2;
    shading.rows = 1;
    // Red, green in red rows, green in blue rows, blue.
    shading.gains = {{{2.0f, 0.9f}, {3.0f, 1.1f}, {4.0f, 1.2f}, {5.0f, 1.3f}}};
    EXPECT_EQ(LensShadingMap(shading, *GetBayerFormat(V4L2_PIX_FMT_SGRBG10P)),
              (std::vector<float>{2.0f, 3.0f, 4.0f, 5.0f, 1.0f, 1.1f, 1.2f, 1.3f}));
    // The even rows have the blue samples.
    EXPECT_EQ(LensShadingMap(shading, *GetBayerFormat(V4L2_PIX_FMT_SBGGR10P)),
              (std::vector<float>{2.0f, 4.0f, 3.0f, 5.0f, 1.0f, 1.2f, 1.1f, 1.3f}));
}

}  // namespace
}  // namespace aidl::android::hardware::camera::mainline
