/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <cstdint>
#include <optional>
#include <vector>

#include "convert/Image.h"

namespace aidl::android::hardware::camera::mainline {

// The edges in a part of an image, small enough to compare them with those of
// another camera that looks at the same scene.
struct ViewSketch {
    static constexpr int32_t kWidth = 128;
    static constexpr int32_t kHeight = 96;

    std::vector<float> edges;
};

// Empty if `region` is too small.
ViewSketch SketchView(const I420Image& image, const Rect& region);

// How much further to the right and down things are in `b` than in `a`, as
// shares of the width and height. Nothing if they do not show the same scene,
// or one without edges.
struct ViewShift {
    double x = 0.0;
    double y = 0.0;
};
std::optional<ViewShift> MatchViews(const ViewSketch& a, const ViewSketch& b);

}  // namespace aidl::android::hardware::camera::mainline
