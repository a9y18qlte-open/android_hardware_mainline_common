/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <cstdint>
#include <memory>
#include <vector>

#include "convert/Image.h"
#include "device/StreamPlanner.h"

namespace aidl::android::hardware::camera::mainline {

// 8 bit brightness, without padding.
struct GrayImage {
    Size size;
    std::vector<uint8_t> data;
};

// Where the eyes of an upright face are, in pixels of the image.
struct FoundFace {
    double x = 0.0;
    double y = 0.0;
    // From one eye to the other.
    double eyes = 0.0;
    // Above 0.5, and hardly above 0.55.
    double confidence = 0.0;
};

// Finds upright faces that look into the camera.
class FaceFinder {
  public:
    virtual ~FaceFinder() = default;

    // The faces of the part `window` of an image that have eyes at least
    // `min_eyes` and at most `max_eyes` pixels apart. The time it takes grows
    // with the window relative to the smallest distance, by the square.
    virtual std::vector<FoundFace> Find(const GrayImage& image, const Rect& window, int min_eyes,
                                        int max_eyes) = 0;

    // For images with an even width and up to `max_side` pixels each way.
    static std::unique_ptr<FaceFinder> Create(int32_t max_side);
};

}  // namespace aidl::android::hardware::camera::mainline
