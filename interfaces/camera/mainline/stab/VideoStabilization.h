/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <algorithm>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

#include "convert/Image.h"
#include "device/CameraDescription.h"
#include "session/CaptureStream.h"
#include "stab/GlWarper.h"
#include "stab/GyroSource.h"
#include "stab/GyroTrack.h"
#include "stab/Stabilizer.h"

namespace aidl::android::hardware::camera::mainline {

// Stabilises the video and preview images of a session. To be used by one
// thread only.
class VideoStabilization {
  public:
    // How much larger the field of view is than the part of it that is shown.
    static constexpr double kMargin = 1.2;

    // An image to make. Either `target` or `image` is set.
    struct Output {
        Size size;
        std::optional<DmaBufYuv> target;
        I420Image* image = nullptr;
        // It has been made, or will be when `fence` signals if that is set.
        bool done = false;
        ::android::base::unique_fd fence;
    };

    // Starts the gyroscope and prepares the GPU. Returns nullptr on failure.
    static std::unique_ptr<VideoStabilization> Create(const CameraDescription& description);
    // For unit tests: `gyro` may be null, when the test fills the track.
    VideoStabilization(const CameraDescription& description, std::unique_ptr<GlWarper> warper,
                       std::shared_ptr<GyroTrack> track, std::unique_ptr<GyroSource> gyro);

    // Logs how long the frames took.
    ~VideoStabilization();

    // What is shown of a field of view.
    static Rect Shown(const Rect& region);

    // Makes `outputs`, which all show `region` (in pixels of the image, without
    // the margin) as far as their aspect ratio allows. `read_out_ns` is the
    // timestamp of the frame (CLOCK_BOOTTIME).
    void Warp(const I420Image& image, const FrameGeometry& geometry, int64_t read_out_ns,
              int64_t exposure_time_ns, const Rect& region, std::vector<Output>* outputs);
    // Whether the gyroscope delivers what is needed. If not, nothing gets steadier.
    bool working() const { return missed_ < kMaxMissed; }
    void ReleaseTargets() { warper_->ReleaseTargets(); }

  private:
    // Frames in a row without the gyroscope: more than it takes to start.
    static constexpr int kMaxMissed = 60;

    const CameraDescription::Stabilization settings_;
    const std::unique_ptr<GlWarper> warper_;
    const std::shared_ptr<GyroTrack> track_;
    const std::unique_ptr<GyroSource> gyro_;
    Stabilizer stabilizer_;
    int missed_ = 0;

    // In nanoseconds.
    struct Duration {
        int64_t total = 0;
        int64_t longest = 0;
        void Add(int64_t time) {
            total += time;
            longest = std::max(longest, time);
        }
    };
    int frames_ = 0;
    Duration copying_;
    Duration waiting_;
    Duration drawing_;
};

}  // namespace aidl::android::hardware::camera::mainline
