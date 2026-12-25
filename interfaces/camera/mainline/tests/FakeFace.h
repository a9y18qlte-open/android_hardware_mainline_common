/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

#include "convert/Image.h"
#include "face/FaceFinder.h"

namespace aidl::android::hardware::camera::mainline {

// Draws a simple face that FaceFinder takes for one: `x`, `y` is the middle between
// the eyes, which are `eyes` pixels apart. `quarters`: how often the head is turned
// clockwise by 90 degrees.
inline void DrawFace(double x, double y, double eyes, int quarters, GrayImage* image) {
    struct Ellipse {
        double x, y, width, height, luma;
    };
    constexpr Ellipse kParts[] = {
            {0, 0.45, 1.15, 1.6, 190},  {-0.5, -0.3, 0.33, 0.09, 90}, {0.5, -0.3, 0.33, 0.09, 90},
            {-0.5, 0, 0.26, 0.13, 60},  {0.5, 0, 0.26, 0.13, 60},     {0, 0.62, 0.2, 0.08, 120},
            {0, 1.05, 0.42, 0.1, 95},
    };
    for (int row = 0; row < image->size.height; ++row) {
        for (int column = 0; column < image->size.width; ++column) {
            double u = (column + 0.5 - x) / eyes;
            double v = (row + 0.5 - y) / eyes;
            for (int i = 0; i < quarters; ++i) {
                const double turned = v;
                v = -u;
                u = turned;
            }
            uint8_t& pixel = image->data[static_cast<size_t>(row) * image->size.width + column];
            double luma = pixel;
            for (const Ellipse& part : kParts) {
                const double distance =
                        std::hypot((u - part.x) / part.width, (v - part.y) / part.height);
                const double share = std::clamp((1.0 - distance) / 0.12, 0.0, 1.0);
                luma += (part.luma - luma) * share;
            }
            pixel = static_cast<uint8_t>(std::lround(luma));
        }
    }
}

inline GrayImage FlatImage(int32_t width, int32_t height, uint8_t luma = 70) {
    return {{width, height}, std::vector<uint8_t>(static_cast<size_t>(width) * height, luma)};
}

}  // namespace aidl::android::hardware::camera::mainline
