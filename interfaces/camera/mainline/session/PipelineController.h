/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <android-base/result.h>

#include "device/StreamPlanner.h"
#include "provider/MediaPipeline.h"

namespace aidl::android::hardware::camera::mainline {

// Sets up a camera's media controller pipeline for capturing: enables its
// links and configures the formats of its stages, and gives access to the
// sensor's controls.
class PipelineController {
  public:
    static ::android::base::Result<std::unique_ptr<PipelineController>> Open(
            std::shared_ptr<const MediaPipeline> pipeline, const DeviceOpeners& open);

    // Configures the pipeline to deliver `fourcc` from sensor frames of
    // `size`. Returns the frame size arriving at the video node.
    ::android::base::Result<Size> Configure(uint32_t fourcc, Size size);

    // Whether the pipeline can also go through a hardware ISP.
    bool has_isp() const { return !pipeline_->isp_paths.empty(); }
    // After Configure(): also sends the frames through the hardware ISP, which
    // scales them to `output`. Returns the size of its images. A failure
    // leaves the pipeline as Configure() did.
    ::android::base::Result<Size> ConfigureIsp(Size output);
    // Takes the ISP out of the pipeline again. It must not be streaming.
    void DisableIsp();
    // After ConfigureIsp(): the ISP's controls, and the video node its images
    // (HardwareIsp::kOutputFormat) arrive at.
    ControlDevice* isp_controls() { return isp_controls_; }
    VideoDevice* isp_device() { return isp_device_.get(); }
    const CaptureFormat& isp_format() const { return isp_format_; }

    // Sets the sensor's frame interval; returns the one applied.
    ::android::base::Result<Fraction> SetFrameInterval(const Fraction& interval);

    // The sensor, for exposure / white balance and other camera controls.
    ControlDevice* sensor() { return sensor_.get(); }
    // The sensor's lens, null if it has none (or it could not be opened).
    ControlDevice* lens() { return lens_.get(); }

  private:
    PipelineController(std::shared_ptr<const MediaPipeline> pipeline, DeviceOpeners open,
                       std::unique_ptr<MediaDevice> media, std::unique_ptr<SubDevice> sensor,
                       std::unique_ptr<SubDevice> lens);

    // Reads the current state of the links, which other cameras of the same
    // media device may have changed.
    ::android::base::Result<void> ReadTopology();
    // Enables the links of `hops` from index `first` on, and disables the others
    // that leave their stages.
    ::android::base::Result<void> EnableLinks(const std::vector<MediaPipeline::Hop>& hops,
                                              size_t first);
    ::android::base::Result<void> EnableLink(const MediaPipeline::Hop& hop);
    ::android::base::Result<Size> SetUpIsp(const MediaPipeline::IspPath& isp,
                                                   Size output);
    ::android::base::Result<SubDevice*> Stage(const std::string& path);

    const std::shared_ptr<const MediaPipeline> pipeline_;
    const DeviceOpeners open_;
    std::unique_ptr<MediaDevice> media_;
    std::unique_ptr<SubDevice> sensor_;
    std::unique_ptr<SubDevice> lens_;
    // Intermediate stages, by device node, opened when first needed.
    std::map<std::string, std::unique_ptr<SubDevice>> stages_;
    // The one in use, or that worked last.
    const MediaPipeline::IspPath* isp_path_ = nullptr;
    ControlDevice* isp_controls_ = nullptr;
    std::unique_ptr<VideoDevice> isp_device_;
    CaptureFormat isp_format_;
};

}  // namespace aidl::android::hardware::camera::mainline
