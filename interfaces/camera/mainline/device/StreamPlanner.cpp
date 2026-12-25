/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#include "device/StreamPlanner.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <set>
#include <tuple>

#include "isp/BayerFormat.h"
#include "v4l2/PixelFormats.h"

namespace aidl::android::hardware::camera::mainline {

namespace {

// Sizes offered in addition to the capture sizes when they fit into the
// largest one: the sizes apps and CTS commonly ask for.
constexpr Size kStandardSizes[] = {
        {2560, 1440}, {1920, 1440}, {1920, 1080}, {1440, 1080}, {1280, 960}, {1280, 720},
        {1024, 768},  {800, 600},   {640, 480},   {320, 240},  {176, 144},
};

// Standard sizes that may be upscaled on the GPU from a smaller hardware ISP
// mode (at up to 30 fps) when no hardware-ISP-sized or processed mode covers them.
constexpr Size kUpscaledSizes[] = {{3840, 2160}};
constexpr Size kMinUpscaleSource = {2560, 1440};
constexpr int32_t kMaxUpscaleFrameRate = 30;
constexpr int64_t kMaxUpscaleFrameDurationNs = 33'333'333;

// Raw modes that are always faster than this are for slow motion.
constexpr int32_t kMaxNormalFrameRate = 60;
// Sizes and rates of slow motion video: Android has no use for rates below
// 120 fps, or that are no multiple of 30.
constexpr Size kHighSpeedSizes[] = {{3840, 2160}, {1920, 1080}, {1280, 720}};
constexpr int32_t kMinHighSpeedFrameRate = 120;
constexpr int32_t kHighSpeedRateStep = 30;
// Steps in which a larger field of view is preferred.
constexpr double kFieldSteps = 20.0;

// Frame rates are rounded to whole numbers; allow a little slack for
// intervals like 1001/30000.
int32_t FrameRate(int64_t frame_duration_ns) {
    if (frame_duration_ns <= 0) return 0;
    return static_cast<int32_t>(std::lround(1e9 / static_cast<double>(frame_duration_ns)));
}

}  // namespace

int64_t CaptureMode::MinFrameDurationNs() const {
    return intervals.empty() ? 0 : intervals.front().ToNanoseconds();
}

StreamPlanner::StreamPlanner(const std::vector<FormatDescription>& formats,
                             int32_t max_upscale_source_width)
    : max_upscale_source_width_(max_upscale_source_width) {
    for (const auto& format : formats) {
        // Processed formats, and raw ones through the software ISP.
        if (!IsProcessedPixelFormat(format.fourcc) && !IsIspPixelFormat(format.fourcc)) continue;
        for (const auto& frame_size : format.sizes) {
            if (frame_size.width == 0 || frame_size.height == 0) continue;
            if (frame_size.intervals.empty()) continue;
            CaptureMode mode;
            mode.fourcc = format.fourcc;
            mode.size = {static_cast<int32_t>(frame_size.width),
                         static_cast<int32_t>(frame_size.height)};
            mode.emulated = format.emulated;
            mode.intervals = frame_size.intervals;
            mode.field = frame_size.field;
            if (IsIspPixelFormat(mode.fourcc) &&
                FrameRate(mode.intervals.back().ToNanoseconds()) > kMaxNormalFrameRate) {
                high_speed_modes_.push_back(std::move(mode));
                continue;
            }
            modes_.push_back(std::move(mode));
        }
    }

    for (const auto& mode : modes_) {
        if (mode.size.Area() > max_size_.Area()) max_size_ = mode.size;
    }

    // Capture sizes plus the standard ones that fit, each with the shortest
    // frame duration of the modes that contain it.
    std::vector<Size> sizes;
    for (const auto& mode : modes_) sizes.push_back(mode.size);
    for (const auto& standard : kStandardSizes) {
        if (max_size_.Contains(standard)) sizes.push_back(standard);
    }
    if (max_size_.width > 0 && max_size_.height > 0 &&
        static_cast<int64_t>(max_size_.width) * 3 != static_cast<int64_t>(max_size_.height) * 4) {
        const int32_t units = std::min(max_size_.width / 64, max_size_.height / 48);
        const Size exact_43 = {units * 64, units * 48};
        if (exact_43.width > 1440 && exact_43.height > 1080) sizes.push_back(exact_43);
    }
    for (const auto& size : sizes) {
        if (IsOutputSize(size)) continue;
        int64_t best = std::numeric_limits<int64_t>::max();
        for (const auto& mode : modes_) {
            if (mode.size.Contains(size)) best = std::min(best, mode.MinFrameDurationNs());
        }
        if (best == std::numeric_limits<int64_t>::max() || best <= 0) continue;
        output_sizes_.push_back({size, best});
    }
    if (max_upscale_source_width_ > 0) {
        for (const auto& upscaled : kUpscaledSizes) {
            if (!max_size_.Contains(upscaled) || IsOutputSize(upscaled)) continue;
            const bool native_supported =
                    std::any_of(modes_.begin(), modes_.end(), [&](const CaptureMode& mode) {
                        return mode.size.Contains(upscaled) &&
                               (!IsIspPixelFormat(mode.fourcc) ||
                                mode.size.width <= max_upscale_source_width_);
                    });
            if (native_supported) continue;
            int64_t best = std::numeric_limits<int64_t>::max();
            for (const auto& mode : modes_) {
                if (!IsIspPixelFormat(mode.fourcc) ||
                    mode.size.width > max_upscale_source_width_ ||
                    !mode.size.Contains(kMinUpscaleSource)) {
                    continue;
                }
                best = std::min(best, mode.MinFrameDurationNs());
            }
            if (best == std::numeric_limits<int64_t>::max() || best <= 0) continue;
            upscaled_sizes_.push_back(upscaled);
            output_sizes_.push_back({upscaled, std::max(best, kMaxUpscaleFrameDurationNs)});
        }
    }
    std::sort(output_sizes_.begin(), output_sizes_.end(),
              [](const OutputSize& a, const OutputSize& b) {
                  return std::make_tuple(a.size.Area(), a.size.width) >
                         std::make_tuple(b.size.Area(), b.size.width);
              });
}

bool StreamPlanner::IsOutputSize(const Size& size) const {
    return std::any_of(output_sizes_.begin(), output_sizes_.end(),
                       [&](const OutputSize& output) { return output.size == size; });
}

bool StreamPlanner::IsUpscaledSize(const Size& size) const {
    return std::find(upscaled_sizes_.begin(), upscaled_sizes_.end(), size) !=
           upscaled_sizes_.end();
}

bool StreamPlanner::NeedsUpscale(const std::vector<Size>& outputs) const {
    return std::any_of(outputs.begin(), outputs.end(),
                       [&](const Size& size) { return IsUpscaledSize(size); });
}

std::vector<int32_t> StreamPlanner::FrameRates() const {
    std::set<int32_t> rates;
    for (const auto& mode : modes_) {
        for (const auto& interval : mode.intervals) {
            const int32_t rate = FrameRate(interval.ToNanoseconds());
            if (rate > 0) rates.insert(rate);
        }
    }
    return std::vector<int32_t>(rates.begin(), rates.end());
}

bool StreamPlanner::HasIsp() const {
    return std::any_of(modes_.begin(), modes_.end(),
                       [](const CaptureMode& mode) { return IsIspPixelFormat(mode.fourcc); });
}

bool StreamPlanner::HasFullField(int32_t frame_rate) const {
    return std::any_of(modes_.begin(), modes_.end(), [&](const CaptureMode& mode) {
        return FrameRate(mode.MinFrameDurationNs()) >= frame_rate && mode.field.IsFull();
    });
}

std::optional<CaptureMode> StreamPlanner::Plan(const std::vector<Size>& outputs,
                                               int32_t frame_rate) const {
    Size needed;
    for (const auto& output : outputs) {
        needed.width = std::max(needed.width, output.width);
        needed.height = std::max(needed.height, output.height);
    }

    // Lower is better.
    auto score = [&](const CaptureMode& mode) {
        const int32_t rate = std::min(FrameRate(mode.MinFrameDurationNs()), frame_rate);
        const auto missing = std::lround((1.0 - mode.field.Area()) * kFieldSteps);
        return std::make_tuple(-rate, missing, mode.size.Area(), IsIspPixelFormat(mode.fourcc),
                               IsCompressedPixelFormat(mode.fourcc), mode.emulated, mode.fourcc);
    };

    const CaptureMode* best = nullptr;
    for (const auto& mode : modes_) {
        if (!mode.size.Contains(needed)) continue;
        if (best == nullptr || score(mode) < score(*best)) best = &mode;
    }
    if (best == nullptr) return std::nullopt;
    return *best;
}

std::optional<CaptureMode> StreamPlanner::PlanPreview(const std::vector<Size>& outputs,
                                                      int32_t frame_rate) const {
    if (!NeedsUpscale(outputs)) return Plan(outputs, frame_rate);
    Size needed = kMinUpscaleSource;
    for (const auto& output : outputs) {
        if (IsUpscaledSize(output)) continue;
        needed.width = std::max(needed.width, output.width);
        needed.height = std::max(needed.height, output.height);
    }
    const int32_t target_rate = std::min(frame_rate, kMaxUpscaleFrameRate);
    auto score = [&](const CaptureMode& mode) {
        const int32_t rate = std::min(FrameRate(mode.MinFrameDurationNs()), target_rate);
        const auto missing = std::lround((1.0 - mode.field.Area()) * kFieldSteps);
        return std::make_tuple(-rate, missing, mode.size.Area(), IsCompressedPixelFormat(mode.fourcc),
                               mode.emulated, mode.fourcc);
    };
    const CaptureMode* best = nullptr;
    for (const auto& mode : modes_) {
        if (!IsIspPixelFormat(mode.fourcc) || mode.size.width > max_upscale_source_width_ ||
            !mode.size.Contains(needed)) {
            continue;
        }
        if (best == nullptr || score(mode) < score(*best)) best = &mode;
    }
    if (best != nullptr) return *best;
    return Plan(outputs, frame_rate);
}

std::vector<HighSpeedOutput> StreamPlanner::HighSpeedOutputs() const {
    std::vector<HighSpeedOutput> outputs;
    for (const auto& size : kHighSpeedSizes) {
        if (!IsOutputSize(size)) continue;
        std::set<int32_t> rates;
        for (const auto& mode : high_speed_modes_) {
            if (!mode.size.Contains(size)) continue;
            for (const auto& interval : mode.intervals) {
                const int32_t rate = FrameRate(interval.ToNanoseconds());
                if (rate >= kMinHighSpeedFrameRate && rate % kHighSpeedRateStep == 0) {
                    rates.insert(rate);
                }
            }
        }
        for (const int32_t rate : rates) outputs.push_back({size, rate});
    }
    return outputs;
}

std::optional<CaptureMode> StreamPlanner::PlanHighSpeed(const HighSpeedOutput& output) const {
    // Lower is better.
    const auto score = [](const CaptureMode& mode) {
        const auto missing = std::lround((1.0 - mode.field.Area()) * kFieldSteps);
        return std::make_tuple(missing, mode.size.Area(), mode.fourcc);
    };
    const CaptureMode* best = nullptr;
    for (const auto& mode : high_speed_modes_) {
        if (!mode.size.Contains(output.size)) continue;
        if (std::none_of(mode.intervals.begin(), mode.intervals.end(),
                         [&](const Fraction& interval) {
                             return FrameRate(interval.ToNanoseconds()) == output.frame_rate;
                         })) {
            continue;
        }
        if (best == nullptr || score(mode) < score(*best)) best = &mode;
    }
    if (best == nullptr) return std::nullopt;
    return *best;
}

}  // namespace aidl::android::hardware::camera::mainline
