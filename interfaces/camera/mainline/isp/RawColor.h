/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <array>
#include <optional>
#include <vector>

#include "isp/BayerFormat.h"
#include "isp/IspTuning.h"

namespace aidl::android::hardware::camera::mainline {

// What a raw converter needs to know about the colours of a sensor, as the
// matrices of a DNG file for daylight (D65). Row major.
struct RawColor {
    // CIE XYZ to raw RGB.
    std::array<double, 9> color_transform;
    // White balanced raw RGB to CIE XYZ (D50).
    std::array<double, 9> forward_matrix;
};

// From the colour correction matrix and the first white point (daylight) of
// the tuning, nullopt when it lacks one of them.
std::optional<RawColor> BuildRawColor(const IspTuning& tuning);

// ANDROID_SENSOR_INFO_COLOR_FILTER_ARRANGEMENT
uint8_t ColorFilterArrangement(const BayerFormat& format);

// ANDROID_STATISTICS_LENS_SHADING_MAP: per grid point the gains for red, green
// in the even rows, green in the odd rows and blue, none below 1.
std::vector<float> LensShadingMap(const LensShading& shading, const BayerFormat& format);

}  // namespace aidl::android::hardware::camera::mainline
