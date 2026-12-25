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
//   Shadow lift: what AE leaves dark to keep highlights, see ToneMap.h. Only
//        with automatic exposure.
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
    // Analogue gain AE uses before it makes frames longer.
    static constexpr double kLongFrameGain = 8.0;
    static constexpr double kMaxDigitalGain = 4.0;
    static constexpr double kMaxLowLightDigitalGain = 8.0;
    static constexpr double kMinWhiteBalanceGain = 0.25;
    static constexpr double kMaxWhiteBalanceGain = 4.0;

    // `sensor` gets the exposure / gain controls; may be null, then only
    // digital gain is used.
    explicit Isp3A(ControlDevice* sensor, GainModel gain_model = {},
                   std::vector<WhitePoint> white_locus = {}, NoiseModel noise = {});

    // When streaming starts: reads the sensor's current exposure and gain,
    // and their ranges.
    struct MeteringRegion {
        double x0 = 0.0;
        double y0 = 0.0;
        double x1 = 1.0;
        double y1 = 1.0;
        // What it counts, against the whole frame.
        double weight = 0.75;
    };

    enum class AwbMode {
        // Keeps the gains as they are, or takes those of the app.
        kOff,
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
    // Makes the frames as short as when streaming started.
    void ResetFrameLength();
    // Longest exposure AE may use, in lines; longer frames make room for it.
    // 0: what fits the frames as they are.
    void SetLongestExposure(int32_t lines) { longest_exposure_ = lines; }
    // Hard upper bound on AE exposure time in lines (e.g. ACTION scene mode),
    // even if the frame is longer. 0: no scene cap.
    void SetMaxExposure(int32_t lines) { max_exposure_ = lines; }
    // Multiplier on WantedShadowLift() (still noise-limited and capped).
    void SetShadowLiftScale(double scale) { shadow_lift_scale_ = std::max(scale, 1.0); }
    // Lines the frames are at least longer than when streaming started.
    void SetShortestFrame(int32_t extra_lines);
    // Exposures AE makes that are longer than this many lines are multiples
    // of it, so that mains powered light does not flicker. 0: any exposure.
    void SetFlickerPeriod(double lines) { flicker_period_ = lines; }
    void SetExposureCompensation(double stops);
    void SetMeteringRegion(std::optional<MeteringRegion> region);
    void SetLowLightBoost(bool enabled);
    void SetAwbMode(AwbMode mode);
    // White balance gains relative to green, with AwbMode::kOff.
    void SetWhiteBalance(double red, double blue);
    void SetLook(const IspLook& look) { params_.look = look; }
    void SetManualExposure(bool manual, std::optional<int32_t> exposure_lines = std::nullopt,
                           std::optional<double> analogue_factor = std::nullopt,
                           std::optional<double> digital_gain = std::nullopt);

    // What a frame lit by the flash needs. `exposure` is in exposure lines x
    // analogue gain factor x digital gain.
    struct FlashExposure {
        double exposure = 0.0;
        double red_gain = 1.0;
        double blue_gain = 1.0;
    };
    // Predicts it from the statistics of a frame without flash and of one lit
    // at torch brightness, `ratio` times weaker than the flash, and the
    // exposures (without digital gain) of these. The white balance stays when
    // it is not automatic.
    std::optional<FlashExposure> MeterFlash(const IspStats& unlit, double unlit_exposure,
                                            const IspStats& lit, double lit_exposure,
                                            double ratio) const;
    // Exposes for a frame lit by the flash, or as it is now, and ignores the
    // statistics of the frames until EndFlash() brings the old white balance
    // back, and the exposure to `exposure`.
    void BeginFlash(const std::optional<FlashExposure>& flash);
    void EndFlash(std::optional<double> exposure);

    // Feeds the statistics of a frame.
    void Update(const IspStats& stats);

    const IspParams& params() const { return params_; }
    bool ae_settled() const { return ae_settled_; }
    bool awb_settled() const { return awb_measured_ && awb_settled_; }
    bool low_light_boost_active() const { return low_light_boost_active_; }
    // Exposure in sensor lines, when the sensor has the control.
    std::optional<int32_t> exposure_lines() const {
        return exposure_range_ ? std::optional<int32_t>(exposure_) : std::nullopt;
    }

    // Lines the frames are longer than when streaming started.
    int32_t extra_lines() const { return extra_lines_; }
    // Counts the exposure changes AE did not make.
    int manual_changes() const { return manual_changes_; }

    // Exposure lines x analogue gain factor x digital gain.
    double TotalExposure() const;
    // Spreads `total` over exposure, analogue and digital gain, e.g. to keep
    // the brightness across a sensor mode change. Ignores the AE lock.
    void SetTotalExposure(double total);

  private:
    // Luminance (without digital gain) and share of clipped samples of a
    // frame, with the weight of the metering region.
    struct Metered {
        double luminance;
        double saturated;
    };
    Metered Meter(const IspStats& stats, double red_gain, double blue_gain) const;
    // Applies a new total exposure (exposure lines x analogue gain factor x
    // digital gain, relative to the current one).
    bool Expose(double ratio);
    void UpdateLowLightBoostState();
    void UpdateShadowLift(const IspStats& stats);
    // Longest exposure AE may use now, in lines.
    int32_t LongestAeExposure() const;
    int32_t AvoidFlicker(int32_t lines) const;
    // Sets the exposure, with frames just long enough for it.
    bool SetExposureLines(int32_t lines);

    ControlDevice* const sensor_;
    const GainModel gain_model_;
    const std::vector<WhitePoint> white_locus_;
    const NoiseModel noise_;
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
    // Has seen a frame, whether it told the white or not.
    bool awb_measured_ = false;
    bool awb_settled_ = true;
    double awb_filter_red_ = 0.0;
    double awb_filter_blue_ = 0.0;
    bool lift_settled_ = true;
    bool ae_settled_ = true;
    int settle_frames_ = 0;

    // Sensor controls, when it has them.
    // The exposure range is the one of the frames as they were at the start.
    std::optional<ControlRange> exposure_range_;
    int32_t exposure_ = 0;
    std::optional<ControlRange> blanking_range_;
    int32_t blanking_ = 0;
    int32_t extra_lines_ = 0;
    int32_t longest_exposure_ = 0;
    int32_t max_exposure_ = 0;
    double shadow_lift_scale_ = 1.0;
    int32_t shortest_frame_ = 0;
    double flicker_period_ = 0.0;
    int manual_changes_ = 0;
    bool in_flash_ = false;
    // White balance gains EndFlash() goes back to.
    std::optional<WhitePoint> before_flash_;
    double lift_before_flash_ = 1.0;
    uint32_t gain_id_ = 0;
    std::optional<ControlRange> gain_range_;
    int32_t gain_ = 0;
};

}  // namespace aidl::android::hardware::camera::mainline
