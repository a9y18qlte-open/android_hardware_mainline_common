/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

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
    static constexpr double kPeakDrop = 0.7;
    static constexpr double kPeakFall = 0.5;
    // A peak less than this much sharper than the dullest position is no
    // peak (flat or dark scene): unfocused.
    static constexpr double kMinContrast = 1.25;
    // A peak below this sharpness is blur from outside the window on a
    // featureless one: unfocused.
    static constexpr double kMinSharpness = 0.005;
    // Continuous AF: the scene changed when the sharpness differs by this
    // much for kChangedFrames frames, and settled when it then changes by
    // less than kSettledChange for kSettledFrames frames.
    static constexpr double kChangedRatio = 0.3;
    static constexpr int kChangedFrames = 6;
    static constexpr double kSettledChange = 0.1;
    static constexpr int kSettledFrames = 4;
    // Time the lens takes to settle after a move, unless the tuning says.
    static constexpr int64_t kSettleNs = 15'000'000;
    // Focus distance of the macro position, in diopters.
    static constexpr float kMacroDiopters = 10.0f;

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
                std::optional<int64_t> window_exposed_ns = std::nullopt);

    // ANDROID_CONTROL_AF_STATE.
    uint8_t state() const { return state_; }
    // The lens is moving (scanning).
    bool moving() const { return phase_ == Phase::kCoarse || phase_ == Phase::kFine; }
    // ANDROID_LENS_FOCUS_DISTANCE of the current position, in diopters.
    float distance() const;
    int32_t position() const { return position_; }

  private:
    enum class Phase { kIdle, kCoarse, kFine, kFocused, kChanged };

    struct Sample {
        int32_t position = 0;
        double sharpness = 0.0;
    };

    bool Continuous() const;
    void StartScan(int64_t now_ns);
    void StopScan();
    void Move(int32_t position, int64_t now_ns);
    // Measures the next position of the scan, or ends it.
    void Step(int64_t now_ns);
    void FinishScan(int64_t now_ns);
    // Lens position of the top of the sharpness curve around the best
    // sampled one.
    int32_t PeakPosition(int32_t best) const;
    void Monitor(double sharpness, int64_t now_ns);
    int32_t ToPosition(float diopters) const;

    ControlDevice* const lens_;
    int32_t minimum_ = 0;
    int32_t maximum_ = 0;
    FocusRange range_;
    int64_t settle_ns_ = kSettleNs;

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

    int32_t position_ = -1;
    int64_t moved_ns_ = 0;
    std::vector<int32_t> targets_;
    size_t next_target_ = 0;
    std::vector<Sample> samples_;
    int drops_ = 0;

    // Continuous monitoring after a scan.
    std::optional<double> reference_;
    double last_ = 0.0;
    int count_ = 0;
};

}  // namespace aidl::android::hardware::camera::mainline
