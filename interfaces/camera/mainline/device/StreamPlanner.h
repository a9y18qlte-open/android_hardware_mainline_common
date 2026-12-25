/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

#include "v4l2/VideoDevice.h"

namespace aidl::android::hardware::camera::mainline {

struct Size {
    int32_t width = 0;
    int32_t height = 0;

    int64_t Area() const { return static_cast<int64_t>(width) * height; }
    // Whether an image of `other` can be cut out of this one.
    bool Contains(const Size& other) const {
        return width >= other.width && height >= other.height;
    }
    bool operator==(const Size& other) const {
        return width == other.width && height == other.height;
    }
    bool operator!=(const Size& other) const { return !(*this == other); }
};

// A way to run the capture device: pixel format, frame size and the frame
// intervals it supports there.
struct CaptureMode {
    uint32_t fourcc = 0;
    Size size;
    bool emulated = false;
    // Shortest first.
    std::vector<Fraction> intervals;
    FieldOfView field = {};

    int64_t MinFrameDurationNs() const;
};

// An output size the camera offers to Android, and the shortest frame
// duration at which it can be produced.
struct OutputSize {
    Size size;
    int64_t min_frame_duration_ns = 0;
};

// A video size and frame rate the camera offers for slow motion.
struct HighSpeedOutput {
    Size size;
    int32_t frame_rate = 0;

    bool operator==(const HighSpeedOutput& other) const {
        return size == other.size && frame_rate == other.frame_rate;
    }
};

// Decides which output sizes a camera offers, and which capture mode feeds a
// given set of output streams.
//
// Every output is produced from a single capture stream by center cropping
// to the output's aspect ratio and scaling down, so an output can be served
// by any capture size that contains it.
//
// Raw Bayer modes that only run faster than 60 fps are left to high speed
// sessions: they show a small part of the scene, or little detail, for the sake
// of the frame rate.
class StreamPlanner {
  public:
    // When `max_upscale_source_width` is positive, standard sizes above it
    // (such as 3840x2160) that fit into the largest sensor mode are also
    // offered if a hardware ISP mode at or below that width can be upscaled to
    // produce them at up to 30 fps.
    explicit StreamPlanner(const std::vector<FormatDescription>& formats,
                           int32_t max_upscale_source_width = 0);

    // Largest first.
    const std::vector<OutputSize>& OutputSizes() const { return output_sizes_; }
    bool IsOutputSize(const Size& size) const;
    bool IsUpscaledSize(const Size& size) const;
    bool NeedsUpscale(const std::vector<Size>& outputs) const;
    // The largest capture size, i.e. the full field of view.
    Size MaxSize() const { return max_size_; }
    // Frame rates (frames per second) that some capture mode supports,
    // ascending.
    std::vector<int32_t> FrameRates() const;
    // Whether a mode for that frame rate shows the full field of view.
    bool HasFullField(int32_t frame_rate) const;
    // Whether any capture mode uses a raw Bayer format through the software ISP.
    bool HasIsp() const;

    // Picks the capture mode for a set of outputs, or nullopt when there is
    // none that contains all of them.
    //
    // Preferred are, in order: `frame_rate` or more (up to that, a higher one
    // wins), the largest field of view, the smallest size, an uncompressed
    // format, a format not emulated by the driver.
    std::optional<CaptureMode> Plan(const std::vector<Size>& outputs,
                                    int32_t frame_rate = 30) const;
    // Like Plan(), but routes upscaled processed outputs through a hardware ISP
    // mode suitable for GPU upscaling (capped at 30 fps) instead of a larger
    // software-ISP-only mode.
    std::optional<CaptureMode> PlanPreview(const std::vector<Size>& outputs,
                                           int32_t frame_rate = 30) const;

    const std::vector<CaptureMode>& Modes() const { return modes_; }

    // Slow motion with the raw modes that Plan() does not use, by size (largest
    // first) and ascending rate.
    std::vector<HighSpeedOutput> HighSpeedOutputs() const;
    // The mode for one of these: the one with the largest field of view, then
    // the smallest.
    std::optional<CaptureMode> PlanHighSpeed(const HighSpeedOutput& output) const;

  private:
    int32_t max_upscale_source_width_ = 0;
    std::vector<CaptureMode> modes_;
    std::vector<CaptureMode> high_speed_modes_;
    std::vector<Size> upscaled_sizes_;
    std::vector<OutputSize> output_sizes_;
    Size max_size_;
};

}  // namespace aidl::android::hardware::camera::mainline
