/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <cstdint>
#include <memory>
#include <vector>

#include "convert/Image.h"
#include "face/FaceFinder.h"

namespace aidl::android::hardware::camera::mainline {

// A face, in the coordinates of the caller's `field`.
struct Face {
    double left = 0.0;
    double top = 0.0;
    double right = 0.0;
    double bottom = 0.0;
    // 1 to 100.
    int score = 0;

    double width() const { return right - left; }
    double height() const { return bottom - top; }
    double x() const { return (left + right) / 2; }
    double y() const { return (top + bottom) / 2; }
};

// Follows faces from image to image. Looks for new ones in all of the image now
// and then only, and otherwise where the known ones were, which takes a small part
// of the time.
class FaceTracker {
  public:
    static constexpr size_t kMaxFaces = 10;
    // Most pixels of an image each way.
    static constexpr int32_t kMaxSide = 320;

    // `orientation`: how far, in degrees, images have to be turned clockwise to be
    // upright while the device is. Faces are also found with the device turned by
    // 90 degrees either way or upside down, after a few images.
    FaceTracker(std::unique_ptr<FaceFinder> finder, int32_t orientation);

    // Takes a look at an image that shows the rectangle `field` of the scene.
    void Update(const GrayImage& image, const Rect& field, int64_t now_ns);

    // The faces seen more than once, the surest first.
    std::vector<Face> faces() const;
    // When the next image is worth a look.
    int64_t next_ns() const { return next_ns_; }

  private:
    struct Track {
        Face face;
        int hits = 1;
        int misses = 0;
    };

    // Finds faces in a part of the turned image.
    std::vector<Face> Find(const Rect& window, double min_eyes, double max_eyes,
                           const Rect& field);
    void Search(const Rect& field, int64_t now_ns);
    void Follow(const Rect& field);
    void Turn(const GrayImage& image);

    const std::unique_ptr<FaceFinder> finder_;
    // In quarters: where faces were upright last, and how many of kTurns were tried
    // since.
    int rotation_;
    size_t turn_ = 0;
    int current_ = 0;
    GrayImage turned_;
    std::vector<Track> tracks_;
    int64_t started_ns_ = 0;
    int64_t searched_ns_ = 0;
    int64_t next_ns_ = 0;
    uint32_t searches_ = 0;
};

}  // namespace aidl::android::hardware::camera::mainline
