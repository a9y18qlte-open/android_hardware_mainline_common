/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <vector>

#include "convert/Image.h"
#include "isp/IspTuning.h"
#include "v4l2/Controls.h"

namespace aidl::android::hardware::camera::mainline {

// Sharpness of a window of an image, for contrast detection autofocus: the
// mean luma gradient (above a noise floor) of the window averaged down to
// about kFocusMeasureWidth pixels across the whole image, relative to its
// mean luma. Only comparable between images of the same size.
inline constexpr int32_t kFocusMeasureWidth = 360;
double FocusMeasure(const I420Image& image, const Rect& window);
// Size of the blocks FocusMeasure() averages an image `width` wide down to.
int32_t FocusMeasureScale(int32_t width);
// FocusMeasure() from the luma sums of `rows` x `columns` blocks of
// `scale` x `scale` pixels. `noise` scales the noise floor, for luma
// noisier than that of a processed image.
double FocusMeasure(const std::vector<int32_t>& blocks, int32_t columns, int32_t rows,
                    int32_t scale, double noise = 1.0);

// Contrast detection autofocus for a lens driven through
// V4L2_CID_FOCUS_ABSOLUTE, implementing Android's AF modes and states:
//   OFF                 - the lens goes to the requested focus distance.
//   AUTO, MACRO         - a scan on AF_TRIGGER_START, then locked.
//   CONTINUOUS_PICTURE, - scans whenever the scene changed and settled;
//   CONTINUOUS_VIDEO      AF_TRIGGER_START locks.
// A scan steps the lens from infinity towards macro until the sharpness
// clearly dropped past a peak, then measures around the peak more finely
// and settles on the top of a parabola through the best position and its
// neighbours (in log sharpness: a Gaussian).
// Sharpness is only taken from frames that started after the lens settled.
class Autofocus {
  public:
    // Coarse scan steps over the focus range, and fine steps per coarse one.
    static constexpr int kCoarseSteps = 9;
    static constexpr int kFineSteps = 2;
    // The coarse scan ends this far below the best sharpness, twice, or
    // kPeakFall below it once.
    static constexpr double kPeakDrop = 0.8;
    static constexpr double kPeakFall = 0.55;
    static constexpr double kMinContrast = 1.25;
    static constexpr double kStrongContrast = 2.0;
    static constexpr double kDimContrast = 3.0;
    static constexpr double kMinSharpness = 0.005;
    static constexpr double kMinLowContrastSharpness = 0.002;
    static constexpr double kMinDimSharpness = 0.0007;
    // Continuous AF: the scene changed when sharpness drops past
    // kChangedRatio (with a scene change) or kStillDropRatio (without) for
    // kChangedFrames frames, and settled after kSettledFrames calmer frames.
    static constexpr double kChangedRatio = 0.3;
    static constexpr double kStillDropRatio = 0.45;
    static constexpr double kSceneChange = 0.15;
    static constexpr double kClimbMinGradient = 1.05;
    static constexpr double kDimClimbMinGradient = 1.10;
    static constexpr double kDimClimbPeakContrast = 1.35;
    static constexpr int kChangedFrames = 8;
    static constexpr double kSettledChange = 0.1;
    static constexpr int kSettledFrames = 5;
    static constexpr int kRefFrames = 3;
    static constexpr int kAeHoldoffFrames = 2;
    static constexpr int64_t kMinRescanIntervalNs = 800'000'000;
    // Time the lens takes to settle after a move, unless the tuning says.
    static constexpr int64_t kSettleNs = 15'000'000;
    // Focus distance of the macro position, in diopters.
    static constexpr float kMacroDiopters = 10.0f;

    struct SceneHint {
        bool ae_settled = true;
        static constexpr int kZones = 12;
        std::array<double, kZones> zones{};
        bool has_zones = false;
    };

    struct Request {
        // ANDROID_CONTROL_AF_MODE / AF_TRIGGER.
        uint8_t mode = 0;
        uint8_t trigger = 0;
        // ANDROID_LENS_FOCUS_DISTANCE for AF_MODE_OFF.
        float distance = 0.0f;
        // AF region, in any fixed coordinates; a change restarts continuous
        // AF.
        Rect region;
    };

    // `lens` may be null: then nothing ever moves and the state stays
    // INACTIVE. Without `range` the lens control's whole range is used.
    explicit Autofocus(ControlDevice* lens, std::optional<FocusRange> range = std::nullopt,
                       std::optional<int64_t> settle_ns = std::nullopt);

    bool available() const { return lens_ != nullptr; }

    // Applies the AF settings of a request, before its frame is captured.
    // `now_ns` is CLOCK_MONOTONIC.
    void Apply(const Request& request, int64_t now_ns);
    // Feeds the sharpness of a frame that started at `frame_ns`
    // (CLOCK_MONOTONIC, 0 if unknown), with frames `interval_ns` apart.
    // `window_exposed_ns`, when known, is when the first row of the measured
    // window started its exposure; the lens has to have settled by then.
    // Otherwise the frame has to start a whole frame after that.
    void Update(double sharpness, int64_t frame_ns, int64_t interval_ns, int64_t now_ns,
                std::optional<int64_t> window_exposed_ns, const SceneHint& scene);
    void Update(double sharpness, int64_t frame_ns, int64_t interval_ns, int64_t now_ns,
                std::optional<int64_t> window_exposed_ns = std::nullopt) {
        Update(sharpness, frame_ns, interval_ns, now_ns, window_exposed_ns, SceneHint{});
    }

    // ANDROID_CONTROL_AF_STATE.
    uint8_t state() const { return state_; }
    // The lens is moving (scanning).
    bool moving() const {
        return phase_ == Phase::kCoarse || phase_ == Phase::kFine || phase_ == Phase::kClimb;
    }
    // ANDROID_LENS_FOCUS_DISTANCE of the current position, in diopters.
    float distance() const;
    int32_t position() const { return position_; }
    void Park();

  private:
    enum class Phase { kIdle, kCoarse, kFine, kClimb, kFocused, kChanged };

    struct Sample {
        int32_t position = 0;
        double sharpness = 0.0;
    };

    bool Continuous() const;
    void StartScan(int64_t now_ns, const char* reason);
    void StartHillClimb(int64_t now_ns, const char* reason);
    void StopScan();
    void Move(int32_t position, int64_t now_ns);
    // Measures the next position of the scan, or ends it.
    void Step(int64_t now_ns);
    void StepClimb(double sharpness, int64_t now_ns);
    void FinishScan(int64_t now_ns);
    void FinishClimb(int32_t position, double best, double dullest, int64_t now_ns);
    void FinishFocus(int64_t now_ns);
    // Lens position of the top of the sharpness curve around the best
    // sampled one.
    int32_t PeakPosition(int32_t best) const;
    void Monitor(double sharpness, const SceneHint& scene, int64_t now_ns);
    int32_t ToPosition(float diopters) const;

    ControlDevice* const lens_;
    int32_t minimum_ = 0;
    int32_t maximum_ = 0;
    FocusRange range_;
    int64_t settle_ns_ = kSettleNs;
    int64_t effective_settle_ns_ = kSettleNs;

    uint8_t mode_ = 0;
    uint8_t state_ = 0;
    Rect region_;
    Phase phase_ = Phase::kIdle;
    // Continuous AF locked by a trigger, or to lock when the scan ends.
    bool locked_ = false;
    bool lock_after_scan_ = false;
    // Continuous AF was cancelled by the current request, which reports
    // INACTIVE although the next scan started.
    bool cancelled_ = false;
    bool focused_ = false;
    bool positioned_ = false;

    int32_t position_ = -1;
    int64_t moved_ns_ = 0;
    int64_t focused_ns_ = 0;
    std::vector<int32_t> targets_;
    size_t next_target_ = 0;
    std::vector<Sample> samples_;
    int drops_ = 0;

    int32_t climb_origin_ = 0;
    int32_t climb_step_ = 1;
    int32_t climb_dir_ = 0;
    int32_t climb_min_ = 0;
    int32_t climb_max_ = 0;
    int32_t climb_pos_ = 0;

    // Continuous monitoring after a scan.
    std::optional<double> reference_;
    double ref_sum_ = 0.0;
    int ref_count_ = 0;
    std::array<double, SceneHint::kZones> ref_zones_{};
    std::array<double, SceneHint::kZones> ref_zones_sum_{};
    int ref_zones_count_ = 0;
    bool has_ref_zones_ = false;
    int ae_holdoff_ = 0;
    double last_ = 0.0;
    int count_ = 0;
};

}  // namespace aidl::android::hardware::camera::mainline
