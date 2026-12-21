/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <cstdint>
#include <optional>
#include <vector>

#include "isp/IspTuning.h"
#include "isp/SoftIsp.h"
#include "v4l2/Controls.h"

namespace aidl::android::hardware::camera::mainline {

// Auto exposure and white balance for the software ISP, from its statistics:
//   AWB: gains that make the bright, nearly neutral zones of the frame
//        neutral: zones near the tuning's white locus count, weighted by
//        brightness and then by closeness to the estimate, and the result
//        stays near the locus. Without zone statistics: gray world.
//   AE:  brings the mean luminance to mid gray, with the sensor's exposure
//        time first (V4L2_CID_EXPOSURE, within the current frame length, so
//        the frame rate stays), then its analogue gain (V4L2_CID_ANALOGUE_GAIN
//        or V4L2_CID_GAIN), then the ISP's digital gain.
// Changes are damped, and AE waits for a change to show in the frames
// (sensors apply them a frame or two late) before it measures again.
class Isp3A {
  public:
    // Mean linear luminance AE aims for: 18% gray.
    static constexpr double kTargetLuminance = 0.18;
    // Deviation AE tolerates before it changes anything (as a ratio).
    static constexpr double kTolerance = 1.15;
    // Frames AE skips after a change.
    static constexpr int kSettleFrames = 2;
    static constexpr double kMaxDigitalGain = 4.0;
    static constexpr double kMaxLowLightDigitalGain = 8.0;
    static constexpr double kMinWhiteBalanceGain = 0.25;
    static constexpr double kMaxWhiteBalanceGain = 4.0;

    // `sensor` gets the exposure / gain controls; may be null, then only
    // digital gain is used.
    explicit Isp3A(ControlDevice* sensor, GainModel gain_model = {},
                   std::vector<WhitePoint> white_locus = {});

    // When streaming starts: reads the sensor's current exposure and gain,
    // and their ranges.
    struct MeteringRegion {
        double x0 = 0.0;
        double y0 = 0.0;
        double x1 = 1.0;
        double y1 = 1.0;
    };

    enum class AwbMode {
        kAuto,
        kIncandescent,
        kFluorescent,
        kWarmFluorescent,
        kDaylight,
        kCloudyDaylight,
        kShade,
    };

    void Start();
    void SetLocks(bool ae, bool awb);
    void SetExposureCompensation(double stops);
    void SetMeteringRegion(std::optional<MeteringRegion> region);
    void SetLowLightBoost(bool enabled);
    void SetAwbMode(AwbMode mode);
    void SetManualExposure(bool manual, std::optional<int32_t> exposure_lines = std::nullopt,
                           std::optional<double> analogue_factor = std::nullopt,
                           std::optional<double> digital_gain = std::nullopt);

    // Feeds the statistics of a frame.
    void Update(const IspStats& stats);

    const IspParams& params() const { return params_; }
    bool ae_settled() const { return ae_settled_; }
    bool low_light_boost_active() const { return low_light_boost_active_; }
    // Exposure in sensor lines, when the sensor has the control.
    std::optional<int32_t> exposure_lines() const {
        return exposure_range_ ? std::optional<int32_t>(exposure_) : std::nullopt;
    }

    // Exposure lines x analogue gain factor x digital gain.
    double TotalExposure() const;
    // Spreads `total` over exposure, analogue and digital gain, e.g. to keep
    // the brightness across a sensor mode change. Ignores the AE lock.
    void SetTotalExposure(double total);

  private:
    // Applies a new total exposure (exposure lines x analogue gain factor x
    // digital gain, relative to the current one).
    bool Expose(double ratio);
    void UpdateLowLightBoostState();

    ControlDevice* const sensor_;
    const GainModel gain_model_;
    const std::vector<WhitePoint> white_locus_;
    IspParams params_;
    bool ae_lock_ = false;
    bool manual_ae_ = false;
    bool awb_lock_ = false;
    AwbMode awb_mode_ = AwbMode::kAuto;
    bool low_light_boost_ = false;
    bool low_light_boost_active_ = false;
    double exposure_compensation_ = 0.0;
    std::optional<MeteringRegion> metering_region_;
    bool awb_started_ = false;
    bool awb_settled_ = true;
    double awb_filter_red_ = 0.0;
    double awb_filter_blue_ = 0.0;
    bool ae_settled_ = true;
    int settle_frames_ = 0;

    // Sensor controls, when it has them.
    std::optional<ControlRange> exposure_range_;
    int32_t exposure_ = 0;
    uint32_t gain_id_ = 0;
    std::optional<ControlRange> gain_range_;
    int32_t gain_ = 0;
};

}  // namespace aidl::android::hardware::camera::mainline
