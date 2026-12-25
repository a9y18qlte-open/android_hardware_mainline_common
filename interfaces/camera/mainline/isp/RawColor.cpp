/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#include "isp/RawColor.h"

#include <algorithm>
#include <cmath>

#include <system/camera_metadata.h>

namespace aidl::android::hardware::camera::mainline {

namespace {

using Matrix = std::array<double, 9>;

constexpr Matrix kXyzToSrgb = {3.2404542,  -1.5371385, -0.4985314, -0.9692660, 1.8760108,
                               0.0415560,  0.0556434,  -0.2040259, 1.0572252};
// With the Bradford adaptation from D65 to D50.
constexpr Matrix kSrgbToXyzD50 = {0.4360747, 0.3850649, 0.1430804, 0.2225045, 0.7168786,
                                  0.0606169, 0.0139322, 0.0971045, 0.7141733};

Matrix Multiply(const Matrix& a, const Matrix& b) {
    Matrix result;
    for (int row = 0; row < 3; ++row) {
        for (int column = 0; column < 3; ++column) {
            double sum = 0.0;
            for (int i = 0; i < 3; ++i) sum += a[row * 3 + i] * b[i * 3 + column];
            result[row * 3 + column] = sum;
        }
    }
    return result;
}

std::optional<Matrix> Invert(const Matrix& m) {
    const Matrix cofactors = {
            m[4] * m[8] - m[5] * m[7], m[2] * m[7] - m[1] * m[8], m[1] * m[5] - m[2] * m[4],
            m[5] * m[6] - m[3] * m[8], m[0] * m[8] - m[2] * m[6], m[2] * m[3] - m[0] * m[5],
            m[3] * m[7] - m[4] * m[6], m[1] * m[6] - m[0] * m[7], m[0] * m[4] - m[1] * m[3]};
    const double determinant = m[0] * cofactors[0] + m[1] * cofactors[3] + m[2] * cofactors[6];
    if (std::abs(determinant) < 1e-6) return std::nullopt;
    Matrix result;
    std::transform(cofactors.begin(), cofactors.end(), result.begin(),
                   [&](double value) { return value / determinant; });
    return result;
}

}  // namespace

std::optional<RawColor> BuildRawColor(const IspTuning& tuning) {
    if (!tuning.ccm.has_value() || tuning.white_locus.empty()) return std::nullopt;
    Matrix ccm;
    std::copy(tuning.ccm->begin(), tuning.ccm->end(), ccm.begin());
    const auto inverse = Invert(ccm);
    if (!inverse.has_value()) return std::nullopt;

    const WhitePoint& white = tuning.white_locus.front();
    const Matrix balance = {white.red, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, white.blue};
    return RawColor{.color_transform = Multiply(balance, Multiply(*inverse, kXyzToSrgb)),
                    .forward_matrix = Multiply(kSrgbToXyzD50, ccm)};
}

uint8_t ColorFilterArrangement(const BayerFormat& format) {
    switch (format.pattern[0]) {
        case BayerColor::kRed:
            return ANDROID_SENSOR_INFO_COLOR_FILTER_ARRANGEMENT_RGGB;
        case BayerColor::kGreenRed:
            return ANDROID_SENSOR_INFO_COLOR_FILTER_ARRANGEMENT_GRBG;
        case BayerColor::kGreenBlue:
            return ANDROID_SENSOR_INFO_COLOR_FILTER_ARRANGEMENT_GBRG;
        case BayerColor::kBlue:
            return ANDROID_SENSOR_INFO_COLOR_FILTER_ARRANGEMENT_BGGR;
    }
}

std::vector<float> LensShadingMap(const LensShading& shading, const BayerFormat& format) {
    const bool red_first =
            format.pattern[0] == BayerColor::kRed || format.pattern[1] == BayerColor::kRed;
    const BayerColor even = red_first ? BayerColor::kGreenRed : BayerColor::kGreenBlue;
    const BayerColor odd = red_first ? BayerColor::kGreenBlue : BayerColor::kGreenRed;
    const BayerColor channels[] = {BayerColor::kRed, even, odd, BayerColor::kBlue};
    const size_t points = static_cast<size_t>(shading.columns) * shading.rows;
    std::vector<float> map;
    map.reserve(points * 4);
    for (size_t i = 0; i < points; ++i) {
        for (const BayerColor channel : channels) {
            map.push_back(std::max(1.0f, shading.gains[static_cast<size_t>(channel)][i]));
        }
    }
    return map;
}

}  // namespace aidl::android::hardware::camera::mainline
