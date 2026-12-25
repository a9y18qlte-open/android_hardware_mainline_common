/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "MainlineCamera_Session"

#include "session/SessionLens.h"

#include <cerrno>

#include <android-base/logging.h>

#include "isp/IspTuning.h"

namespace aidl::android::hardware::camera::mainline {

namespace {

using ::android::base::Error;
using ::android::base::Result;

IspTuning LoadTuning(const Properties::DeviceProperties& properties) {
    IspTuning tuning;
    if (properties.tuning.has_value()) {
        if (auto loaded = LoadIspTuning(*properties.tuning)) {
            tuning = std::move(*loaded);
        } else {
            LOG(ERROR) << "cannot load ISP tuning " << *properties.tuning;
        }
    }
    if (properties.black_level.has_value()) tuning.black_level = properties.black_level;
    return tuning;
}

}  // namespace

Result<std::unique_ptr<SessionLens>> SessionLens::Open(
        std::shared_ptr<const CameraDescription> description, const DeviceOpeners& open,
        const std::shared_ptr<PipelineAllocator>& pipelines, bool yields) {
    std::string node = description->candidate().info.path;
    std::shared_ptr<const MediaPipeline> path = description->candidate().pipeline;
    std::unique_ptr<PipelineAllocator::Lease> lease;
    if (path != nullptr && pipelines != nullptr) {
        lease = pipelines->Acquire(path, yields);
        if (lease == nullptr) {
            return Error(EUSERS) << description->candidate().key
                                 << ": the open cameras use its hardware";
        }
        path = lease->pipeline();
        node = path->video_node;
    }

    auto device = open.video(node);
    if (!device.ok()) return device.error();
    std::unique_ptr<PipelineController> pipeline;
    if (path != nullptr) {
        auto controller = PipelineController::Open(path, open);
        if (!controller.ok()) return controller.error();
        pipeline = std::move(*controller);
    }
    return std::unique_ptr<SessionLens>(new SessionLens(std::move(description), std::move(lease),
                                                        std::move(*device), std::move(pipeline)));
}

SessionLens::SessionLens(std::shared_ptr<const CameraDescription> description,
                         std::unique_ptr<PipelineAllocator::Lease> lease,
                         std::unique_ptr<VideoDevice> device,
                         std::unique_ptr<PipelineController> pipeline)
    : description_(std::move(description)),
      lease_(std::move(lease)),
      stream_(std::move(device), std::move(pipeline),
              LoadTuning(description_->candidate().properties), description_->active_array()) {}

SessionLens::~SessionLens() {
    stream_.Stop();
    stream_.ParkLens();
}

}  // namespace aidl::android::hardware::camera::mainline
