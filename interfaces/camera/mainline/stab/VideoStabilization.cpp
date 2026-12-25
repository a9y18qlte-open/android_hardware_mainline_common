/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "MainlineCamera_Stabilization"

#include "stab/VideoStabilization.h"

#include <fcntl.h>
#include <time.h>

#include <algorithm>
#include <cmath>

#include <android-base/logging.h>
#include <android-base/stringprintf.h>
#include <android/sync.h>

#include "convert/FormatConverter.h"

namespace aidl::android::hardware::camera::mainline {

namespace {

// The gyroscope reports with a delay of a few milliseconds.
constexpr int64_t kGyroTimeoutNs = 25'000'000;

constexpr int kFenceTimeoutMs = 1000;

int64_t NowNs() {
    timespec now = {};
    clock_gettime(CLOCK_MONOTONIC, &now);
    return now.tv_sec * 1'000'000'000LL + now.tv_nsec;
}

Rect Union(const Rect& a, const Rect& b) {
    const int32_t x = std::min(a.x, b.x);
    const int32_t y = std::min(a.y, b.y);
    return {x, y, std::max(a.x + a.width, b.x + b.width) - x,
            std::max(a.y + a.height, b.y + b.height) - y};
}

}  // namespace

std::unique_ptr<VideoStabilization> VideoStabilization::Create(
        const CameraDescription& description) {
    if (!description.stabilization().has_value()) return nullptr;
    auto track = std::make_shared<GyroTrack>();
    auto gyro = GyroSource::Start(track);
    if (gyro == nullptr) return nullptr;
    auto warper = GlWarper::Create();
    if (warper == nullptr) return nullptr;
    return std::make_unique<VideoStabilization>(description, std::move(warper), std::move(track),
                                                std::move(gyro));
}

VideoStabilization::VideoStabilization(const CameraDescription& description,
                                       std::unique_ptr<GlWarper> warper,
                                       std::shared_ptr<GyroTrack> track,
                                       std::unique_ptr<GyroSource> gyro)
    : settings_(description.stabilization().value_or(CameraDescription::Stabilization{})),
      warper_(std::move(warper)),
      track_(std::move(track)),
      gyro_(std::move(gyro)),
      stabilizer_(description.candidate().rotation,
                  description.candidate().facing == Facing::kFront) {}

VideoStabilization::~VideoStabilization() {
    if (frames_ == 0) return;
    const auto print = [&](const Duration& duration) {
        return ::android::base::StringPrintf("%.1f (%.1f)", duration.total / 1e6 / frames_,
                                             duration.longest / 1e6);
    };
    LOG(INFO) << frames_ << " frames, milliseconds on average (at most): copy "
              << print(copying_) << ", wait for the gyroscope " << print(waiting_) << ", draw "
              << print(drawing_);
}

Rect VideoStabilization::Shown(const Rect& region) {
    Rect shown;
    shown.width = static_cast<int32_t>(std::lround(region.width / kMargin));
    shown.height = static_cast<int32_t>(std::lround(region.height / kMargin));
    shown.x = region.x + (region.width - shown.width) / 2;
    shown.y = region.y + (region.height - shown.height) / 2;
    return shown;
}

void VideoStabilization::Warp(const I420Image& image, const FrameGeometry& geometry,
                              int64_t read_out_ns, int64_t exposure_time_ns, const Rect& region,
                              std::vector<Output>* outputs) {
    if (outputs->empty()) return;
    std::vector<Rect> parts;
    for (const Output& output : *outputs) {
        parts.push_back(CenterCropToAspect(Shown(region), output.size));
    }
    StabilizerFrame frame;
    frame.size = image.size();
    frame.focal = geometry.array_width * settings_.focal_length;
    frame.center_x = geometry.center_x;
    frame.center_y = geometry.center_y;
    frame.shown = parts.front();
    for (const Rect& part : parts) frame.shown = Union(frame.shown, part);
    frame.read_out_ns = read_out_ns - geometry.after_ns + settings_.gyro_offset_ns;
    frame.readout_time_ns = geometry.readout_ns;
    frame.exposure_time_ns = exposure_time_ns;

    if (frames_ == 0) {
        LOG(DEBUG) << frame.size.width << "x" << frame.size.height << " images, focal length "
                   << frame.focal << ", read out in " << frame.readout_time_ns / 1'000 << " us";
    }
    ++frames_;
    // The gyroscope reports in the meantime.
    const int64_t start = NowNs();
    const bool copied = warper_->SetImage(image);
    const int64_t copied_at = NowNs();
    const bool known = track_->WaitFor(Stabilizer::NeededUntil(frame),
                                       missed_ == 0 ? kGyroTimeoutNs : 0);
    const int64_t known_at = NowNs();
    copying_.Add(copied_at - start);
    waiting_.Add(known_at - copied_at);
    if (known) {
        missed_ = 0;
    } else if (working() && ++missed_ == kMaxMissed) {
        LOG(ERROR) << "the gyroscope delivers no samples, no video stabilisation";
    }
    const std::vector<WarpMesh> meshes = stabilizer_.Warp(*track_, frame, parts);
    if (!copied) return;

    bool drawn = true;
    for (size_t i = 0; i < outputs->size(); ++i) {
        Output& output = (*outputs)[i];
        output.done = output.target.has_value()
                              ? warper_->Draw(meshes[i], *output.target)
                              : output.image != nullptr &&
                                        warper_->Draw(meshes[i], output.size, output.image);
        drawn &= output.done;
    }
    ::android::base::unique_fd fence;
    if (!warper_->Finish(&fence) || !drawn) {
        LOG(ERROR) << "frame not stabilised";
        // The caller writes to the targets.
        if (fence.get() >= 0) sync_wait(fence.get(), kFenceTimeoutMs);
        for (Output& output : *outputs) output.done = false;
    } else if (fence.get() >= 0) {
        for (Output& output : *outputs) {
            if (!output.target.has_value()) continue;
            output.fence.reset(fcntl(fence.get(), F_DUPFD_CLOEXEC, 0));
            if (output.fence.get() < 0) sync_wait(fence.get(), kFenceTimeoutMs);
        }
    }
    drawing_.Add(NowNs() - known_at);
}

}  // namespace aidl::android::hardware::camera::mainline
