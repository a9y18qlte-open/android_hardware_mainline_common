/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <array>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <aidl/android/hardware/camera/device/StreamConfiguration.h>
#include <system/camera_metadata.h>

#include "bokeh/Bokeh.h"
#include "device/StreamPlanner.h"
#include "isp/BayerFormat.h"
#include "isp/IspTuning.h"
#include "provider/Discovery.h"
#include "utils/Metadata.h"

namespace aidl::android::hardware::camera::mainline {

// Maximum number of output streams per session, by kind
// (ANDROID_REQUEST_MAX_NUM_OUTPUT_STREAMS): one RAW (when the camera has raw
// output), three processed (YUV / PRIVATE) and one stalling (JPEG).
constexpr int kMaxRawStreams = 1;
constexpr int kMaxProcessedStreams = 3;
constexpr int kMaxStallingStreams = 1;

// Frames that can be in flight in the pipeline
// (ANDROID_REQUEST_PIPELINE_MAX_DEPTH).
constexpr uint8_t kPipelineMaxDepth = 4;

// Frame rate of the preview in a high speed session: that many frames per
// second go to the display, the video gets all of them.
constexpr int32_t kHighSpeedPreviewRate = 30;
// Maximum number of streams of such a session.
constexpr int kMaxHighSpeedStreams = 2;

class LensSet;

// Everything about a camera that is fixed once it is discovered, shared by
// the camera device, its sessions and the request templates.
class CameraDescription {
  public:
    static constexpr int32_t kBaseIso = 100;

    // `flash_levels`: torch strength levels of the camera's flash, 0 if it
    // has none.
    static std::shared_ptr<const CameraDescription> Create(const CameraCandidate& candidate,
                                                           int32_t flash_levels = 0);

    // A logical multi-camera: like the main one of `lenses`, but with the zoom
    // range of all of them.
    static std::shared_ptr<const CameraDescription> CreateLogical(
            std::shared_ptr<const LensSet> lenses);

    // Copy of this description advertising BOKEH_STILL_CAPTURE with `bokeh`.
    std::shared_ptr<const CameraDescription> WithBokeh(BokehInfo bokeh) const;

    const CameraCandidate& candidate() const { return candidate_; }
    const StreamPlanner& planner() const { return planner_; }
    const Metadata& characteristics() const { return characteristics_; }

    bool internal() const { return candidate_.internal; }
    bool has_flash() const { return flash_levels_ > 0; }
    // The sensor has a focusing lens.
    bool has_lens() const {
        return candidate_.pipeline != nullptr && !candidate_.pipeline->lens_subdev.empty();
    }
    bool has_isp() const { return planner_.HasIsp(); }
    // ANDROID_CONTROL_AE_AVAILABLE_ANTIBANDING_MODES
    std::vector<uint8_t> antibanding_modes() const {
        if (!has_isp() || !candidate_.sensor_exposure.has_value()) {
            return {ANDROID_CONTROL_AE_ANTIBANDING_MODE_AUTO};
        }
        return {ANDROID_CONTROL_AE_ANTIBANDING_MODE_OFF, ANDROID_CONTROL_AE_ANTIBANDING_MODE_50HZ,
                ANDROID_CONTROL_AE_ANTIBANDING_MODE_60HZ,
                ANDROID_CONTROL_AE_ANTIBANDING_MODE_AUTO};
    }
    // Whether results can have faces, and the face priority scene mode works.
    bool has_face_detection() const { return candidate_.face_detection; }
    bool has_manual_exposure() const {
        return exposure_time_range_.has_value() && sensitivity_range_.has_value();
    }
    // RAW16 output: the frames of the largest raw Bayer mode.
    struct RawOutput {
        Size size;
        BayerFormat format;
        int32_t black_level = 0;
        NoiseModel noise;
        // ANDROID_STATISTICS_LENS_SHADING_MAP, empty if unknown.
        std::vector<float> shading_map;
    };
    const std::optional<RawOutput>& raw_output() const { return raw_output_; }
    // What images are made with unless the app sets it, for cameras that let it
    // (ANDROID_REQUEST_AVAILABLE_CAPABILITIES_MANUAL_POST_PROCESSING).
    struct PostProcessing {
        std::array<float, 9> ccm;
        // (in, out) pairs.
        std::vector<float> tone_curve;
    };
    const std::optional<PostProcessing>& post_processing() const { return post_processing_; }
    // Video stabilisation.
    struct Stabilization {
        // Relative to the width of the active array.
        double focal_length = 1.0;
        // See IspTuning::gyro_offset_ns.
        int64_t gyro_offset_ns = 0;
    };
    // Set for cameras that can do that.
    const std::optional<Stabilization>& stabilization() const { return stabilization_; }
    // Points of a tone curve.
    static constexpr int32_t kMaxCurvePoints = 128;
    // The full field of view: ANDROID_SENSOR_INFO_ACTIVE_ARRAY_SIZE.
    Size active_array() const { return planner_.MaxSize(); }
    float min_zoom() const { return min_zoom_; }
    float max_zoom() const { return max_zoom_; }
    // Set for a logical multi-camera.
    const std::shared_ptr<const LensSet>& lenses() const { return lenses_; }
    // Set when BOKEH_STILL_CAPTURE is available.
    const std::optional<BokehInfo>& bokeh() const { return bokeh_; }
    // ANDROID_CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES as (min, max) pairs.
    const std::vector<std::array<int32_t, 2>>& fps_ranges() const { return fps_ranges_; }
    // What high speed sessions offer (ANDROID_CONTROL_AVAILABLE_HIGH_SPEED_VIDEO_CONFIGURATIONS):
    // needs a hardware ISP. Every rate comes with the fixed range and one for
    // the preview, from kHighSpeedPreviewRate up.
    const std::vector<HighSpeedOutput>& high_speed_outputs() const { return high_speed_outputs_; }
    const std::vector<uint8_t>& ae_modes() const { return ae_modes_; }
    const std::vector<uint8_t>& awb_modes() const { return awb_modes_; }
    std::array<int32_t, 2> ae_compensation_range() const { return ae_compensation_range_; }
    std::optional<std::array<int64_t, 2>> exposure_time_range() const {
        return exposure_time_range_;
    }
    std::optional<std::array<int32_t, 2>> sensitivity_range() const { return sensitivity_range_; }
    std::array<int32_t, 2> post_raw_boost_range() const { return post_raw_boost_range_; }
    int32_t jpeg_max_size() const { return jpeg_max_size_; }
    float focal_length() const { return focal_length_; }
    float aperture() const { return aperture_; }
    // IspTuning::magnification
    std::optional<float> magnification() const { return magnification_; }

    // Checks a stream configuration and picks the capture mode for it (for
    // high speed sessions that of the lowest rate).
    // Returns nullopt, with the reason in `why`, if it is not supported.
    std::optional<CaptureMode> PlanStreams(const device::StreamConfiguration& config,
                                           std::string* why) const;

    // Next to another camera, apps may count on streams up to 1920x1440, one of
    // two up to 1280x720 only
    // (https://source.android.com/docs/core/camera/concurrent-streaming).
    static constexpr Size kMaxConcurrentSize = {1920, 1440};
    // Whether the camera has the sizes for that.
    bool SupportsConcurrentStreams() const;
    // PlanStreams() for a camera that streams next to another one. JPEGs may
    // have any size.
    bool PlanConcurrentStreams(const device::StreamConfiguration& config, std::string* why) const;

  private:
    CameraDescription(const CameraCandidate& candidate, int32_t flash_levels);
    CameraDescription(const CameraDescription&) = default;
    void BuildCharacteristics();
    std::optional<CaptureMode> PlanHighSpeedStreams(const device::StreamConfiguration& config,
                                                    std::string* why) const;
    // The characteristics of the RAW output, if there can be one.
    void BuildRawOutput(const IspTuning& tuning);

    CameraCandidate candidate_;
    const int32_t flash_levels_;
    StreamPlanner planner_;
    std::shared_ptr<const LensSet> lenses_;
    float min_zoom_ = 1.0f;
    float max_zoom_ = 1.0f;
    std::vector<std::array<int32_t, 2>> fps_ranges_;
    std::vector<HighSpeedOutput> high_speed_outputs_;
    std::vector<uint8_t> ae_modes_;
    std::vector<uint8_t> awb_modes_;
    std::array<int32_t, 2> ae_compensation_range_ = {0, 0};
    std::optional<std::array<int64_t, 2>> exposure_time_range_;
    std::optional<std::array<int32_t, 2>> sensitivity_range_;
    std::array<int32_t, 2> post_raw_boost_range_ = {100, 100};
    int32_t jpeg_max_size_ = 0;
    float focal_length_ = 0.0f;
    float aperture_ = 0.0f;
    std::optional<float> magnification_;
    std::optional<RawOutput> raw_output_;
    std::optional<PostProcessing> post_processing_;
    std::optional<Stabilization> stabilization_;
    std::optional<BokehInfo> bokeh_;
    Metadata characteristics_;
};

}  // namespace aidl::android::hardware::camera::mainline
