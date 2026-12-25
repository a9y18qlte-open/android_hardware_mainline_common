/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <memory>
#include <optional>

#include <android-base/result.h>

#include "device/CameraDescription.h"
#include "provider/PipelineAllocator.h"
#include "session/CaptureStream.h"
#include "session/PipelineController.h"
#include "v4l2/VideoDevice.h"

namespace aidl::android::hardware::camera::mainline {

// An open camera of a session: a session has one, that of a logical
// multi-camera up to two.
class SessionLens {
  public:
    // How its frames are captured (see CaptureStream::Configure()).
    struct Plan {
        CapturePlan preview;
        std::optional<CapturePlan> still;
        std::optional<CapturePlan> fast;
    };

    // Opens the capture device. `pipelines` finds a path through the media
    // device next to those of the other open cameras (EUSERS if there is none);
    // without it the camera's first one is used. See PipelineAllocator::Acquire()
    // for `yields`.
    static ::android::base::Result<std::unique_ptr<SessionLens>> Open(
            std::shared_ptr<const CameraDescription> description, const DeviceOpeners& open,
            const std::shared_ptr<PipelineAllocator>& pipelines, bool yields);
    ~SessionLens();

    const CameraDescription& description() const { return *description_; }
    CaptureStream& stream() { return stream_; }
    void Configure(const Plan& plan) { stream_.Configure(plan.preview, plan.still, plan.fast); }
    // Another camera waits for the path.
    bool Wanted() const { return lease_ != nullptr && lease_->Wanted(); }

  private:
    SessionLens(std::shared_ptr<const CameraDescription> description,
                std::unique_ptr<PipelineAllocator::Lease> lease,
                std::unique_ptr<VideoDevice> device, std::unique_ptr<PipelineController> pipeline);

    const std::shared_ptr<const CameraDescription> description_;
    // Given back after the devices are closed.
    const std::unique_ptr<PipelineAllocator::Lease> lease_;
    CaptureStream stream_;
};

}  // namespace aidl::android::hardware::camera::mainline
