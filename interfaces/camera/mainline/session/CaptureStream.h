/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <functional>
#include <future>
#include <memory>
#include <optional>

#include <android-base/result.h>

#include "convert/Image.h"
#include "device/StreamPlanner.h"
#include "isp/Autofocus.h"
#include "isp/HardwareIsp.h"
#include "isp/Isp3A.h"
#include "isp/SoftIsp.h"
#include "session/DeviceControls.h"
#include "session/PipelineController.h"
#include "session/RequestSettings.h"
#include "session/SensorHistory.h"
#include "v4l2/VideoDevice.h"

namespace aidl::android::hardware::camera::mainline {

// A capture mode and how its frames are processed.
struct CapturePlan {
    CaptureMode mode;
    // Size of the processed raw Bayer frames (see SoftIsp::SetScale).
    SoftIsp::Scale scale = SoftIsp::kFull;
    // Size of the images the hardware ISP makes, empty for that of the scale.
    Size image = {};
    // True when a processed stream is larger than `mode.size`, so keep the full
    // frame on the hardware ISP for GPU upscaling instead of CPU ROI demosaic.
    bool upscale = false;
};

// AF state as of a captured frame.
struct FocusState {
    uint8_t state = 0;
    bool moving = false;
    float distance = 0.0f;
};

// Exposure state as of a captured frame.
struct ExposureState {
    bool valid = false;
    std::optional<int64_t> exposure_time_ns;
    std::optional<int32_t> sensitivity;
    std::optional<int64_t> frame_duration_ns;
    int32_t post_raw_sensitivity_boost = 100;
    bool low_light_boost_active = false;
    // Auto exposure and white balance are done with the scene.
    bool ae_settled = false;
    bool awb_settled = false;
    // Of the sensor.
    double analogue_gain = 1.0;
    // White balance gains, relative to green.
    double red_gain = 1.0;
    double blue_gain = 1.0;
    IspLook look;
    // That of the tone curve, or for still captures the shadow lift.
    double shadow_lift = 1.0;
};

// What a frame measured, and how it was exposed.
struct Measurement {
    IspStats stats;
    // Exposure lines x analogue gain factor, at 1x mode sensitivity.
    double exposure = 0.0;
    // The same with the digital gain that AE wanted.
    double total_exposure = 0.0;
    // When its first row started to expose (CLOCK_MONOTONIC), 0 if unknown.
    int64_t exposed_ns = 0;
};

// Light a frame has to be taken with.
struct FrameLight {
    // The frame was read out after this time (CLOCK_MONOTONIC), e.g. some time
    // after the flash came on; 0 for any frame.
    int64_t not_before_ns = 0;
    // All of it was exposed after this time.
    int64_t exposed_after_ns = 0;
    // Called as soon as the frame is there, before it is processed.
    std::function<void()> exposed;
};

// Where the last image lies in what the camera sees, and when it was read out.
struct FrameGeometry {
    // Width of the active array and position of its middle, in pixels of the image.
    double array_width = 0.0;
    double center_x = 0.0;
    double center_y = 0.0;
    // Time it took to read out the rows of the image, and what was left of the
    // frame after them. 0 if unknown.
    int64_t readout_ns = 0;
    int64_t after_ns = 0;
};

// The capture device of a session: streams in the capture mode of the
// current stream configuration and turns frames into I420 images.
class CaptureStream {
  public:
    // `pipeline` is set for a sensor behind a media controller; the pipeline
    // is configured before the video node, and the sensor gets the camera
    // controls, and its lens (if any) is focused by contrast detection AF.
    // Raw Bayer capture modes go through the software ISP, with `tuning`.
    // When the pipeline has a hardware ISP, that one makes the images of the
    // preview mode, and the software ISP only measures the raw frames.
    // AF regions are in coordinates of `active_array`.
    CaptureStream(std::unique_ptr<VideoDevice> device,
                  std::unique_ptr<PipelineController> pipeline = nullptr,
                  IspTuning tuning = {}, Size active_array = {});
    ~CaptureStream();

    // Sets the capture plans for the next frames: `preview` for most
    // requests, `still` (when set) for still captures, `fast` (when set) for
    // requests with a frame rate that `preview` does not reach. Stops
    // streaming; the next Capture() starts again.
    void Configure(const CapturePlan& preview, std::optional<CapturePlan> still = std::nullopt,
                   std::optional<CapturePlan> fast = std::nullopt);

    // Applies the settings of a request, (re)starting streaming if needed
    // (e.g. the frame interval or the capture mode has to change). The
    // exposure carries over a mode change, scaled by the modes' sensitivity.
    // Still captures stay in the preview mode (at full resolution) when it
    // is too dark for the still mode, i.e. it would need more than the
    // maximum digital gain, unless `raw` asks for the frame itself.
    ::android::base::Result<void> Prepare(const RequestSettings& settings, bool still = false,
                                          bool raw = false);

    // Waits for the next usable frame and converts it into `image`. Returns
    // its CLOCK_BOOTTIME timestamp. Frames the driver flags as corrupt or
    // that fail to decode are skipped, and so are frames without the `light`.
    // ENODEV means the device is gone. While the session handles a frame, the
    // next one is converted in the background.
    // Still captures at full resolution get the better processing of
    // SoftIsp::ProcessStill(), and average a few frames when that pays.
    // When `raw` is set, it gets the samples of the frame. `image` may be null
    // then.
    ::android::base::Result<int64_t> Capture(I420Image* image, const FrameLight& light = {},
                                             RawImage* raw = nullptr);

    // Waits for the next usable frame and only measures it (raw Bayer capture
    // modes), which keeps exposure, white balance and focus up to date.
    ::android::base::Result<void> Meter();

    // Exposes the next frames for the flash, from what was measured without it
    // and with the flash at torch brightness. Without these the exposure stays.
    // EndFlash() goes back to the exposure for `unlit`.
    void BeginFlash(const std::optional<Measurement>& unlit,
                    const std::optional<Measurement>& lit);
    void EndFlash();

    void Stop();
    void ParkLens() { af_.Park(); }

    // Maps an active-array region into coordinates of the last image Capture()
    // returned (accounting for full-resolution ROI demosaicing).
    Rect MapRegion(const Rect& active_array_region) const;

    // Of the last image Capture() returned.
    FrameGeometry Geometry() const;

    // State of AF after the last frame Capture() returned.
    const FocusState& focus() const { return focus_; }
    // Exposure state as of the last frame Capture() returned.
    const ExposureState& exposure() const { return exposure_; }
    // What that frame measured (raw Bayer capture modes only).
    const std::optional<Measurement>& measurement() const { return measurement_; }

  private:
    struct Frame {
        int64_t timestamp_ns;
        int64_t monotonic_ns;
        ExposureState exposure;
        std::optional<Measurement> measurement;
        std::optional<Rect> roi;
        Size size;
    };

    ::android::base::Result<Frame> CaptureFrame(I420Image* image, const FrameLight& light,
                                                RawImage* raw = nullptr);
    // Whether averaging the next frames pays for a still capture.
    bool WantsBurst() const;
    // The image of a still capture from `frame`, and from the next ones when that
    // pays. Unless `keep_frame`, which rules that out, `frame` is given back to
    // the device, and streaming stops when the preview needs another mode. `raw`
    // gets the samples when it is set.
    bool ProcessStill(const CapturedFrame& frame, const SensorHistory::State& sensor, bool keep_frame,
                      I420Image* image, RawImage* raw);
    Rect MapRegionFor(const Rect& region, const std::optional<Rect>& roi, Size image) const;
    // Size of the images of the software ISP, or of the frames of a mode that
    // needs none.
    Size ProcessedSize() const;
    ::android::base::Result<void> StartStreaming();
    void StopStreaming();
    // Sets up the hardware ISP if it can serve the current mode.
    void ConfigureHardwareIsp();
    void DropHardwareIsp();
    enum class HardwareImage { kOk, kAhead, kFailed };
    // The hardware ISP's image of the raw frame of that time.
    HardwareImage ReadHardwareImage(int64_t frame_ns, I420Image* image);
    // Gives back the images the hardware ISP has made.
    void SkipHardwareImages();
    // Duration of a line and of the frames as they are now, 0 if unknown.
    int64_t LineNs() const;
    int64_t FrameNs() const;
    void Apply3ASettings(const RequestSettings& settings);
    // What the sensor is set to now.
    SensorHistory::State SensorState() const;
    void Settle();
    void Discard();
    double FrameRate() const;
    // Too many frames for the software ISP.
    bool IsFast() const;
    // Frames that may wait to be used.
    size_t Backlog() const;
    // Exposure changes made up to now show in the frames after this time.
    void WaitForExposure(int64_t old_frame_ns);
    double Sensitivity() const;
    // When the first row of `window` (in pixels of the image) of a frame
    // read out by `frame_ns` started its exposure, if known.
    std::optional<int64_t> WindowExposed(int64_t frame_ns, const Rect& window) const;

    std::unique_ptr<VideoDevice> device_;
    std::unique_ptr<PipelineController> pipeline_;
    ControlDevice* const sensor_;
    DeviceControls controls_;
    // For raw Bayer capture modes.
    SoftIsp isp_;
    // Set while the hardware ISP is part of the pipeline.
    std::optional<HardwareIsp> hardware_isp_;
    // Images are taken from it (not for still captures).
    bool hardware_images_ = false;
    int hardware_failures_ = 0;
    std::optional<CapturedFrame> pending_isp_frame_;
    // Of the last frame measured, for the images of the hardware ISP.
    LowBitStats low_bits_;
    Isp3A isp_3a_;
    Autofocus af_;
    const Size active_array_;
    Rect af_region_;
    std::optional<Rect> roi_;
    std::optional<Rect> frame_roi_;
    Size image_size_;
    // Frames of the current mode are measured for AF (the preview mode;
    // still captures in another mode are not comparable).
    bool af_frames_ = false;
    bool prefetch_ = false;
    // The next frame becomes a still capture, whose exposure is automatic.
    bool still_quality_ = false;
    bool still_burst_ = false;
    bool force_burst_ = false;
    // Only every so many frames are used.
    uint32_t frame_step_ = 1;
    bool raw_ = false;
    // Differs from the mode's size when a pipeline stage scales.
    Size frame_size_;
    // The one of the two that the requests use now.
    CapturePlan preview_;
    CapturePlan normal_;
    std::optional<CapturePlan> fast_;
    std::optional<CapturePlan> still_;
    CaptureMode mode_;
    // Total exposure (see Isp3A) at 1x sensitivity, to apply when streaming
    // starts again after a mode change.
    std::optional<double> carried_exposure_;
    std::optional<CaptureFormat> format_;
    Fraction interval_;
    // Lines of a frame including vertical blanking (0 if unknown).
    int32_t frame_lines_ = 0;
    // Those of them that the sensor cannot expose for.
    int32_t exposure_margin_ = 0;
    SensorHistory sensor_history_;
    // Frames up to this time (CLOCK_MONOTONIC) may not show the manual settings.
    int64_t settled_after_ns_ = 0;
    // Frames to skip while a hardware ISP control update latches.
    int settle_frames_ = 0;
    FocusState focus_;
    ExposureState exposure_;
    std::optional<Measurement> measurement_;
    // Total exposure at 1x sensitivity to go back to after the flash.
    std::optional<double> unlit_exposure_;
    I420Image next_;
    std::future<::android::base::Result<Frame>> pending_;
    std::optional<::android::base::Result<Frame>> prefetched_;
};

}  // namespace aidl::android::hardware::camera::mainline
