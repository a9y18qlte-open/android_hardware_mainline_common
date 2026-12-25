/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "MainlineCamera_Isp"

#include "isp/Isp3A.h"

#include <linux/videodev2.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <optional>
#include <utility>

#include <android-base/logging.h>

#include "isp/ToneMap.h"

namespace aidl::android::hardware::camera::mainline {

namespace {

// Temporal filter and hysteresis for AWB (in log-gain space).
constexpr double kAwbFilter = 0.10;
constexpr double kAwbStartThreshold = 0.06;
constexpr double kAwbStopThreshold = 0.02;
constexpr double kAwbSpeed = 0.06;
constexpr double kMaxAwbStep = 0.025;
// The same for the shadow lift (its logarithm).
constexpr double kLiftStartThreshold = 0.12;
constexpr double kLiftStopThreshold = 0.03;
constexpr double kLiftSpeed = 0.15;
constexpr double kMaxLiftStep = 0.1;
// Exponent applied to the AE correction, < 1 to approach smoothly.
constexpr double kAeDamping = 0.7;
// Largest correction per AE update.
constexpr double kMaxAeStep = 4.0;
// More clipped samples than this means overexposed, whatever the mean.
constexpr double kMaxSaturated = 0.05;
// Level the flash may bring the brightest areas to (linear).
constexpr double kFlashHighlight = 0.7;

// AWB, in log(R/G), log(B/G): zones further than kNeutralDistance from the
// white locus are coloured, clipping and darkness taper smoothly across
// kClippedStart..kClippedEnd and kDarkZone..2*kDarkZone of the 95th
// percentile green, and kDarkFloor damps low-signal noise. The estimate is
// refined kRefinements times with a Cauchy kernel of width kCluster, and
// kept within kLocusOffset of the locus bounds.
constexpr double kNeutralDistance = 0.3;
constexpr double kDarkZone = 0.05;
constexpr double kClippedStart = 0.002;
constexpr double kClippedEnd = 0.02;
constexpr double kDarkFloor = 0.01;
constexpr double kCluster = 0.15;
constexpr int kRefinements = 2;
constexpr double kLocusOffset = 0.2;

struct Chroma {
    double red;
    double blue;
};

// Nearest point on the locus.
Chroma NearestOnLocus(const std::vector<Chroma>& locus, const Chroma& point) {
    Chroma nearest = locus.front();
    double best = std::numeric_limits<double>::max();
    for (size_t i = 0; i + 1 < locus.size(); ++i) {
        const Chroma& a = locus[i];
        const double dr = locus[i + 1].red - a.red;
        const double db = locus[i + 1].blue - a.blue;
        const double length = dr * dr + db * db;
        if (length <= 0.0) continue;
        const double t = std::clamp(
                ((point.red - a.red) * dr + (point.blue - a.blue) * db) / length, 0.0, 1.0);
        const Chroma candidate = {a.red + t * dr, a.blue + t * db};
        const double distance = std::hypot(point.red - candidate.red, point.blue - candidate.blue);
        if (distance < best) {
            best = distance;
            nearest = candidate;
        }
    }
    return nearest;
}

double Distance(const Chroma& a, const Chroma& b) {
    return std::hypot(a.red - b.red, a.blue - b.blue);
}

std::optional<Chroma> LocusPointAt(const std::vector<WhitePoint>& points, double t) {
    if (points.size() < 2) return std::nullopt;
    std::vector<Chroma> locus;
    locus.reserve(points.size());
    for (const auto& point : points) {
        if (point.red <= 0.0 || point.blue <= 0.0) return std::nullopt;
        locus.push_back({std::log(point.red), std::log(point.blue)});
    }
    std::vector<double> lengths(locus.size(), 0.0);
    for (size_t i = 1; i < locus.size(); ++i) {
        lengths[i] = lengths[i - 1] + Distance(locus[i - 1], locus[i]);
    }
    const double total = lengths.back();
    if (total <= 0.0) return Chroma{points.front().red, points.front().blue};
    const double target = std::clamp(t, 0.0, 1.0) * total;
    for (size_t i = 1; i < locus.size(); ++i) {
        if (target <= lengths[i] || i + 1 == locus.size()) {
            const double span = lengths[i] - lengths[i - 1];
            const double frac = span > 0.0 ? (target - lengths[i - 1]) / span : 0.0;
            return Chroma{std::exp(locus[i - 1].red + (locus[i].red - locus[i - 1].red) * frac),
                          std::exp(locus[i - 1].blue +
                                   (locus[i].blue - locus[i - 1].blue) * frac)};
        }
    }
    return std::nullopt;
}

// R/G and B/G of the light, if the statistics tell.
std::optional<Chroma> EstimateWhite(const IspStats& stats, const std::vector<WhitePoint>& points) {
    constexpr double kTiny = 1e-4;
    std::vector<Chroma> locus;
    for (const auto& point : points) locus.push_back({std::log(point.red), std::log(point.blue)});

    struct Candidate {
        Chroma point;
        double green;
        double weight;
    };
    std::vector<Candidate> candidates;
    std::vector<double> greens;
    for (const auto& zone : stats.zones) {
        if (zone.saturated >= kClippedEnd || zone.green < kTiny || zone.red < kTiny ||
            zone.blue < kTiny) {
            continue;
        }
        const double clip_weight =
                zone.saturated <= kClippedStart
                        ? 1.0
                        : (kClippedEnd - zone.saturated) / (kClippedEnd - kClippedStart);
        const Chroma point = {std::log(zone.red / zone.green), std::log(zone.blue / zone.green)};
        double neutrality = 1.0;
        if (locus.size() >= 2) {
            const double distance = Distance(point, NearestOnLocus(locus, point));
            if (distance >= kNeutralDistance) continue;
            neutrality = 1.0 - distance / kNeutralDistance;
        }
        greens.push_back(zone.green);
        candidates.push_back({point, zone.green, neutrality * clip_weight});
    }
    double brightest = 0.0;
    if (!greens.empty()) {
        const size_t index = static_cast<size_t>(0.95 * (greens.size() - 1));
        std::nth_element(greens.begin(), greens.begin() + index, greens.end());
        brightest = greens[index];
    }
    std::vector<Chroma> chroma;
    std::vector<double> weights;
    const double dark_lo = kDarkZone * brightest;
    for (const auto& candidate : candidates) {
        if (candidate.green <= dark_lo) continue;
        const double dark_weight =
                std::min(1.0, (candidate.green - dark_lo) / std::max(dark_lo, kTiny));
        const double snr_weight = candidate.green / (candidate.green + kDarkFloor);
        chroma.push_back(candidate.point);
        weights.push_back(candidate.green * candidate.green * candidate.weight * dark_weight *
                          snr_weight);
    }

    Chroma estimate;
    auto average = [&](auto&& weight_of) {
        double sum = 0.0;
        Chroma total = {0.0, 0.0};
        for (size_t i = 0; i < chroma.size(); ++i) {
            const double weight = weight_of(i);
            sum += weight;
            total.red += weight * chroma[i].red;
            total.blue += weight * chroma[i].blue;
        }
        if (sum <= 0.0) return false;
        estimate = {total.red / sum, total.blue / sum};
        return true;
    };
    if (average([&](size_t i) { return weights[i]; })) {
        for (int i = 0; i < kRefinements; ++i) {
            const Chroma previous = estimate;
            if (!average([&](size_t j) {
                    const double distance = Distance(chroma[j], previous) / kCluster;
                    return weights[j] / (1.0 + distance * distance);
                })) {
                estimate = previous;
                break;
            }
        }
    } else if (stats.red > kTiny && stats.green > kTiny && stats.blue > kTiny) {
        estimate = {std::log(stats.red / stats.green), std::log(stats.blue / stats.green)};
    } else {
        return std::nullopt;
    }

    if (locus.size() >= 2) {
        const Chroma nearest = NearestOnLocus(locus, estimate);
        const double distance = Distance(estimate, nearest);
        if (distance > kLocusOffset) {
            const double share = kLocusOffset / distance;
            estimate = {nearest.red + (estimate.red - nearest.red) * share,
                        nearest.blue + (estimate.blue - nearest.blue) * share};
        }
        double min_red = locus.front().red, max_red = locus.front().red;
        double min_blue = locus.front().blue, max_blue = locus.front().blue;
        for (const auto& point : locus) {
            min_red = std::min(min_red, point.red);
            max_red = std::max(max_red, point.red);
            min_blue = std::min(min_blue, point.blue);
            max_blue = std::max(max_blue, point.blue);
        }
        estimate.red = std::clamp(estimate.red, min_red, max_red);
        estimate.blue = std::clamp(estimate.blue, min_blue, max_blue);
    }
    return Chroma{std::exp(estimate.red), std::exp(estimate.blue)};
}

}  // namespace

Isp3A::Isp3A(ControlDevice* sensor, GainModel gain_model, std::vector<WhitePoint> white_locus,
             NoiseModel noise)
    : sensor_(sensor),
      gain_model_(gain_model),
      white_locus_(std::move(white_locus)),
      noise_(noise) {
    if (!white_locus_.empty()) {
        const WhitePoint& neutral = white_locus_[(white_locus_.size() - 1) / 2];
        if (neutral.red > 0.0 && neutral.blue > 0.0) {
            params_.red_gain =
                    std::clamp(1.0 / neutral.red, kMinWhiteBalanceGain, kMaxWhiteBalanceGain);
            params_.blue_gain =
                    std::clamp(1.0 / neutral.blue, kMinWhiteBalanceGain, kMaxWhiteBalanceGain);
        }
    }
}

void Isp3A::Start() {
    settle_frames_ = 0;
    ae_settled_ = false;
    low_light_boost_active_ = false;
    exposure_range_.reset();
    gain_range_.reset();
    blanking_range_.reset();
    extra_lines_ = 0;
    shortest_frame_ = 0;
    if (sensor_ == nullptr) return;

    exposure_range_ = sensor_->GetControlRange(V4L2_CID_EXPOSURE);
    const auto exposure = sensor_->GetControl(V4L2_CID_EXPOSURE);
    if (!exposure_range_.has_value() || !exposure.has_value()) {
        exposure_range_.reset();
    } else {
        exposure_ = *exposure;
        const auto blanking = sensor_->GetControl(V4L2_CID_VBLANK);
        if (blanking.has_value()) {
            blanking_range_ = sensor_->GetControlRange(V4L2_CID_VBLANK);
            blanking_ = *blanking;
        }
    }
    for (const uint32_t id : {V4L2_CID_ANALOGUE_GAIN, V4L2_CID_GAIN}) {
        const auto range = sensor_->GetControlRange(id);
        const auto gain = sensor_->GetControl(id);
        if (range.has_value() && gain.has_value() && range->maximum > range->minimum &&
            gain_model_.Factor(range->minimum, range->minimum).has_value() &&
            gain_model_.Factor(range->maximum, range->minimum).has_value()) {
            gain_id_ = id;
            gain_range_ = range;
            gain_ = *gain;
            params_.analogue_gain = gain_model_.Factor(gain_, range->minimum).value_or(1.0);
            break;
        }
    }
    LOG(DEBUG) << "AE: exposure "
               << (exposure_range_ ? std::to_string(exposure_) : std::string("n/a")) << ", gain "
               << (gain_range_ ? std::to_string(gain_) : std::string("n/a"));
}

void Isp3A::ResetFrameLength() {
    shortest_frame_ = 0;
    if (extra_lines_ == 0) return;
    SetExposureLines(std::min(exposure_, exposure_range_->maximum));
}

void Isp3A::SetShortestFrame(int32_t extra_lines) {
    if (extra_lines == shortest_frame_) return;
    shortest_frame_ = extra_lines;
    if (exposure_range_ && blanking_range_) SetExposureLines(exposure_);
}

int32_t Isp3A::LongestAeExposure() const {
    int32_t longest = exposure_range_->maximum;
    if (blanking_range_.has_value()) {
        const int32_t room = std::max(0, blanking_range_->maximum - blanking_);
        longest = std::clamp(longest_exposure_, longest, longest + room);
    }
    return longest;
}

int32_t Isp3A::AvoidFlicker(int32_t lines) const {
    if (flicker_period_ <= 1.0 || lines < flicker_period_) return lines;
    return static_cast<int32_t>(std::lround(std::floor(lines / flicker_period_) * flicker_period_));
}

bool Isp3A::SetExposureLines(int32_t lines) {
    int32_t extra = 0;
    if (blanking_range_.has_value()) {
        extra = std::clamp(std::max(lines - exposure_range_->maximum, shortest_frame_), 0,
                           std::max(0, blanking_range_->maximum - blanking_));
    }
    lines = std::clamp(lines, std::max(exposure_range_->minimum, 1),
                       exposure_range_->maximum + extra);
    // The frame has to be long enough for the exposure at any time.
    if (extra > extra_lines_ && !sensor_->SetControl(V4L2_CID_VBLANK, blanking_ + extra)) {
        return false;
    }
    const bool set = lines == exposure_ || sensor_->SetControl(V4L2_CID_EXPOSURE, lines);
    if (set) exposure_ = lines;
    if (extra < extra_lines_ && set) sensor_->SetControl(V4L2_CID_VBLANK, blanking_ + extra);
    if (extra > extra_lines_ || set) extra_lines_ = extra;
    return set;
}

void Isp3A::SetLocks(bool ae, bool awb) {
    ae_lock_ = ae;
    awb_lock_ = awb;
}

void Isp3A::SetExposureCompensation(double stops) {
    exposure_compensation_ = stops;
}

void Isp3A::SetMeteringRegion(std::optional<MeteringRegion> region) {
    metering_region_ = std::move(region);
}

void Isp3A::SetLowLightBoost(bool enabled) {
    low_light_boost_ = enabled;
    if (!enabled) {
        low_light_boost_active_ = false;
        params_.digital_gain = std::min(params_.digital_gain, kMaxDigitalGain);
    }
}

void Isp3A::SetAwbMode(AwbMode mode) {
    const bool was_auto = awb_mode_ == AwbMode::kAuto;
    awb_mode_ = mode;
    if (mode == AwbMode::kAuto) {
        if (!was_auto) {
            awb_started_ = false;
            awb_measured_ = false;
        }
        return;
    }
    if (mode == AwbMode::kOff) return;
    double t = 0.18;
    switch (mode) {
        case AwbMode::kShade:
            t = 0.0;
            break;
        case AwbMode::kCloudyDaylight:
            t = 0.08;
            break;
        case AwbMode::kDaylight:
            t = 0.18;
            break;
        case AwbMode::kFluorescent:
            t = 0.40;
            break;
        case AwbMode::kWarmFluorescent:
            t = 0.55;
            break;
        case AwbMode::kIncandescent:
            t = 0.70;
            break;
        case AwbMode::kOff:
        case AwbMode::kAuto:
            return;
    }
    if (const auto white = LocusPointAt(white_locus_, t)) {
        params_.red_gain =
                std::clamp(1.0 / white->red, kMinWhiteBalanceGain, kMaxWhiteBalanceGain);
        params_.blue_gain =
                std::clamp(1.0 / white->blue, kMinWhiteBalanceGain, kMaxWhiteBalanceGain);
        awb_settled_ = true;
    }
}

void Isp3A::SetWhiteBalance(double red, double blue) {
    params_.red_gain = std::clamp(red, kMinWhiteBalanceGain, kMaxWhiteBalanceGain);
    params_.blue_gain = std::clamp(blue, kMinWhiteBalanceGain, kMaxWhiteBalanceGain);
}

void Isp3A::SetManualExposure(bool manual, std::optional<int32_t> exposure_lines,
                              std::optional<double> analogue_factor,
                              std::optional<double> digital_gain) {
    const bool was_manual = manual_ae_;
    manual_ae_ = manual;
    if (!manual) {
        if (was_manual) settle_frames_ = 0;
        return;
    }
    low_light_boost_active_ = false;
    ae_settled_ = true;
    params_.shadow_lift = 1.0;
    lift_settled_ = true;
    if (exposure_range_ && exposure_lines.has_value()) {
        if (*exposure_lines != exposure_) {
            const int32_t old_exposure = exposure_;
            if (SetExposureLines(*exposure_lines) && exposure_ != old_exposure) ++manual_changes_;
        }
    }
    if (gain_range_ && analogue_factor.has_value()) {
        const int32_t minimum = gain_range_->minimum;
        const double max_factor =
                gain_model_.Factor(gain_range_->maximum, minimum).value_or(1.0);
        const double factor = std::clamp(*analogue_factor, 1.0, max_factor);
        const int32_t step = std::max(gain_range_->step, 1);
        int32_t new_gain = minimum + (gain_model_.Value(factor, minimum) - minimum) / step * step;
        new_gain = std::clamp(new_gain, minimum, gain_range_->maximum);
        if (new_gain != gain_ && sensor_->SetControl(gain_id_, new_gain)) {
            ++manual_changes_;
            gain_ = new_gain;
            params_.analogue_gain = gain_model_.Factor(gain_, minimum).value_or(1.0);
        }
    }
    if (digital_gain.has_value()) {
        params_.digital_gain = std::clamp(*digital_gain, 1.0, kMaxLowLightDigitalGain);
    }
}

void Isp3A::UpdateLowLightBoostState() {
    if (!low_light_boost_) {
        low_light_boost_active_ = false;
        return;
    }
    if (params_.digital_gain > 1.25) {
        low_light_boost_active_ = true;
    } else if (params_.digital_gain <= 1.05) {
        low_light_boost_active_ = false;
    }
}

Isp3A::Metered Isp3A::Meter(const IspStats& stats, double red_gain, double blue_gain) const {
    // Luminance (BT.601 weights) after white balance.
    auto luminance_of = [&](double red, double green, double blue) {
        return 0.299 * red * red_gain + 0.587 * green + 0.114 * blue * blue_gain;
    };
    double luminance = luminance_of(stats.red, stats.green, stats.blue);
    double saturated = stats.saturated;
    constexpr size_t kExpectedZones = IspStats::kZoneColumns * IspStats::kZoneRows;
    if (metering_region_.has_value() && stats.zones.size() == kExpectedZones) {
        const int cols = IspStats::kZoneColumns;
        const int rows = IspStats::kZoneRows;
        const int col0 = std::clamp(static_cast<int>(std::floor(metering_region_->x0 * cols)), 0,
                                    cols - 1);
        const int col1 = std::clamp(static_cast<int>(std::ceil(metering_region_->x1 * cols)),
                                    col0 + 1, cols);
        const int row0 = std::clamp(static_cast<int>(std::floor(metering_region_->y0 * rows)), 0,
                                    rows - 1);
        const int row1 = std::clamp(static_cast<int>(std::ceil(metering_region_->y1 * rows)),
                                    row0 + 1, rows);
        double red = 0.0, green = 0.0, blue = 0.0, sat = 0.0;
        int count = 0;
        for (int r = row0; r < row1; ++r) {
            for (int c = col0; c < col1; ++c) {
                const IspZone& zone = stats.zones[r * cols + c];
                red += zone.red;
                green += zone.green;
                blue += zone.blue;
                sat += zone.saturated;
                ++count;
            }
        }
        if (count > 0) {
            const double region_lum = luminance_of(red / count, green / count, blue / count);
            const double region_sat = sat / count;
            const double weight = metering_region_->weight;
            luminance = weight * region_lum + (1.0 - weight) * luminance;
            saturated = weight * region_sat + (1.0 - weight) * saturated;
        }
    }
    return {luminance, saturated};
}

std::optional<Isp3A::FlashExposure> Isp3A::MeterFlash(const IspStats& unlit, double unlit_exposure,
                                                      const IspStats& lit, double lit_exposure,
                                                      double ratio) const {
    constexpr size_t kZones = IspStats::kZoneColumns * IspStats::kZoneRows;
    constexpr double kTiny = 1e-9;
    if (!unlit.valid || !lit.valid || unlit.zones.size() != kZones || lit.zones.size() != kZones ||
        unlit_exposure <= 0.0 || lit_exposure <= 0.0) {
        return std::nullopt;
    }
    // The scene with the flash, by a unit of exposure.
    IspStats scene;
    scene.valid = true;
    scene.saturated = unlit.saturated;
    std::vector<double> bright;
    for (size_t i = 0; i < kZones; ++i) {
        const IspZone& before = unlit.zones[i];
        const IspZone& after = lit.zones[i];
        // Clipped without the flash: too far away for it, and the difference
        // is one of the exposures only.
        const bool clipped = before.saturated > kClippedEnd;
        const auto light = [&](double IspZone::*color) {
            const double ambient = before.*color / unlit_exposure;
            const double torch = after.*color / lit_exposure - ambient;
            return ambient + (clipped ? 0.0 : ratio * std::max(torch, 0.0));
        };
        const IspZone zone = {light(&IspZone::red), light(&IspZone::green), light(&IspZone::blue),
                              before.saturated};
        scene.zones.push_back(zone);
        if (clipped) continue;
        scene.red += zone.red;
        scene.green += zone.green;
        scene.blue += zone.blue;
        bright.push_back(std::max({zone.red, zone.green, zone.blue}));
    }
    // What stays clipped anyway does not tell how much light the rest needs.
    if (bright.empty()) return std::nullopt;
    scene.red /= bright.size();
    scene.green /= bright.size();
    scene.blue /= bright.size();

    // The brightest areas the flash can light must not clip.
    const size_t index = static_cast<size_t>((1.0 - kMaxSaturated) * (bright.size() - 1));
    std::nth_element(bright.begin(), bright.begin() + index, bright.end());
    double longest = kFlashHighlight / std::max(bright[index], kTiny);
    // Neither must those that nearly did without it.
    if (unlit.saturated > kMaxSaturated / 2) longest = std::min(longest, unlit_exposure);

    const double target =
            std::clamp(kTargetLuminance * std::pow(2.0, exposure_compensation_), 0.01, 0.85);
    FlashExposure flash = {0.0, params_.red_gain, params_.blue_gain};
    const auto expose = [&] {
        const double luminance = Meter(scene, flash.red_gain, flash.blue_gain).luminance;
        flash.exposure = std::min(target / std::max(luminance, kTiny), longest);
    };
    expose();
    if (awb_mode_ == AwbMode::kAuto && !awb_lock_) {
        IspStats exposed = scene;
        const auto scale = [&](auto& stats) {
            stats.red *= flash.exposure;
            stats.green *= flash.exposure;
            stats.blue *= flash.exposure;
        };
        scale(exposed);
        for (IspZone& zone : exposed.zones) scale(zone);
        if (const auto white = EstimateWhite(exposed, white_locus_)) {
            flash.red_gain =
                    std::clamp(1.0 / white->red, kMinWhiteBalanceGain, kMaxWhiteBalanceGain);
            flash.blue_gain =
                    std::clamp(1.0 / white->blue, kMinWhiteBalanceGain, kMaxWhiteBalanceGain);
            expose();
        }
    }
    return flash;
}

void Isp3A::BeginFlash(const std::optional<FlashExposure>& flash) {
    in_flash_ = true;
    lift_before_flash_ = std::exchange(params_.shadow_lift, 1.0);
    if (!flash.has_value()) return;
    before_flash_ = {params_.red_gain, params_.blue_gain};
    SetTotalExposure(flash->exposure);
    params_.red_gain = flash->red_gain;
    params_.blue_gain = flash->blue_gain;
    ++manual_changes_;
}

void Isp3A::EndFlash(std::optional<double> exposure) {
    if (std::exchange(in_flash_, false)) params_.shadow_lift = lift_before_flash_;
    if (before_flash_.has_value()) {
        params_.red_gain = before_flash_->red;
        params_.blue_gain = before_flash_->blue;
        before_flash_.reset();
    }
    if (exposure.has_value()) {
        SetTotalExposure(*exposure);
        settle_frames_ = kSettleFrames;
    }
}

void Isp3A::UpdateShadowLift(const IspStats& stats) {
    const double wanted =
            WantedShadowLift(stats, params_.red_gain, params_.blue_gain, params_.digital_gain,
                             params_.analogue_gain, noise_, shadow_lift_scale_);
    const double distance = std::log(wanted / params_.shadow_lift);
    if (lift_settled_ && std::abs(distance) > kLiftStartThreshold) lift_settled_ = false;
    if (lift_settled_) return;
    if (std::abs(distance) <= kLiftStopThreshold) {
        lift_settled_ = true;
        return;
    }
    const double step = std::clamp(distance * kLiftSpeed, -kMaxLiftStep, kMaxLiftStep);
    params_.shadow_lift = std::clamp(params_.shadow_lift * std::exp(step), 1.0, kMaxShadowLift);
}

void Isp3A::Update(const IspStats& stats) {
    if (!stats.valid || in_flash_) return;

    constexpr double kTiny = 1e-4;
    const bool ae_settling = !ae_lock_ && settle_frames_ > 0;
    if (awb_mode_ == AwbMode::kAuto && !awb_lock_ && (!awb_started_ || !ae_settling)) {
        awb_measured_ = true;
        if (const auto white = EstimateWhite(stats, white_locus_)) {
            const double red =
                    std::clamp(1.0 / white->red, kMinWhiteBalanceGain, kMaxWhiteBalanceGain);
            const double blue =
                    std::clamp(1.0 / white->blue, kMinWhiteBalanceGain, kMaxWhiteBalanceGain);
            if (!awb_started_) {
                params_.red_gain = red;
                params_.blue_gain = blue;
                awb_filter_red_ = std::log(red);
                awb_filter_blue_ = std::log(blue);
                awb_settled_ = true;
                awb_started_ = true;
            } else {
                awb_filter_red_ += (std::log(red) - awb_filter_red_) * kAwbFilter;
                awb_filter_blue_ += (std::log(blue) - awb_filter_blue_) * kAwbFilter;
                const double dr = awb_filter_red_ - std::log(params_.red_gain);
                const double db = awb_filter_blue_ - std::log(params_.blue_gain);
                const double distance = std::hypot(dr, db);
                if (awb_settled_ && distance > kAwbStartThreshold) awb_settled_ = false;
                if (!awb_settled_) {
                    if (distance <= kAwbStopThreshold) {
                        awb_settled_ = true;
                    } else {
                        const double step = std::min(distance * kAwbSpeed, kMaxAwbStep);
                        const double scale = step / distance;
                        params_.red_gain = std::clamp(params_.red_gain * std::exp(dr * scale),
                                                      kMinWhiteBalanceGain, kMaxWhiteBalanceGain);
                        params_.blue_gain = std::clamp(params_.blue_gain * std::exp(db * scale),
                                                       kMinWhiteBalanceGain, kMaxWhiteBalanceGain);
                    }
                }
            }
            LOG(VERBOSE) << "AWB: target " << red << "/" << blue << " gains " << params_.red_gain
                         << "/" << params_.blue_gain;
        }
    }

    UpdateLowLightBoostState();
    if (manual_ae_ || ae_lock_) {
        ae_settled_ = true;
        return;
    }
    if (settle_frames_ > 0) {
        ae_settled_ = false;
        --settle_frames_;
        return;
    }
    UpdateShadowLift(stats);
    const Metered metered = Meter(stats, params_.red_gain, params_.blue_gain);
    const double luminance = metered.luminance * params_.digital_gain;
    const double saturated = metered.saturated;
    const double ev_scale = std::pow(2.0, exposure_compensation_);
    const double target = std::clamp(kTargetLuminance * ev_scale, 0.01, 0.85);
    const double max_saturated =
            std::clamp(kMaxSaturated * std::max(1.0, ev_scale), kMaxSaturated, 0.4);
    double ratio = target / std::max(luminance, kTiny);
    if (saturated > max_saturated) ratio = std::min(ratio, 0.7);
    // A manual exposure, lower frame rate, or scene cap may have left it too long.
    const int32_t max_allowed =
            max_exposure_ > 0 && exposure_range_
                    ? std::min(LongestAeExposure(),
                               std::max(max_exposure_, exposure_range_->minimum))
                    : (exposure_range_ ? LongestAeExposure() : 0);
    const bool too_long = exposure_range_ && exposure_ > max_allowed;
    if (too_long && ratio < kTolerance && ratio > 1.0 / kTolerance) {
        ae_settled_ = !Expose(1.0);
        return;
    }
    if (saturated <= max_saturated && ratio < kTolerance && ratio > 1.0 / kTolerance) {
        ae_settled_ = true;
        return;
    }
    ratio = std::clamp(std::pow(ratio, kAeDamping), 1.0 / kMaxAeStep, kMaxAeStep);
    ae_settled_ = !Expose(ratio);
    UpdateLowLightBoostState();
}

double Isp3A::TotalExposure() const {
    // Everything relative to the minimum gain (1x).
    const double exposure = exposure_range_ ? std::max(exposure_, 1) : 1.0;
    const double gain =
            gain_range_ ? gain_model_.Factor(gain_, gain_range_->minimum).value_or(1.0) : 1.0;
    return exposure * gain * params_.digital_gain;
}

void Isp3A::SetTotalExposure(double total) {
    if (total > 0.0) Expose(total / TotalExposure());
}

bool Isp3A::Expose(double ratio) {
    double target = TotalExposure() * ratio;
    const double old_digital = params_.digital_gain;

    int32_t new_exposure = exposure_;
    if (exposure_range_) {
        const int32_t minimum = std::max(exposure_range_->minimum, 1);
        int32_t normal = std::max(exposure_range_->maximum, minimum);
        int32_t longest = std::max(LongestAeExposure(), minimum);
        if (max_exposure_ > 0) {
            normal = std::clamp(max_exposure_, minimum, normal);
            longest = std::min(longest, normal);
        }
        double wanted = std::min<double>(target, std::min(normal, longest));
        if (longest > normal) {
            double gain = 1.0;
            if (gain_range_) {
                gain = std::min(kLongFrameGain,
                                gain_model_.Factor(gain_range_->maximum, gain_range_->minimum)
                                        .value_or(1.0));
            }
            wanted = std::max(wanted, std::min<double>(target / gain, longest));
        }
        new_exposure = std::max(AvoidFlicker(static_cast<int32_t>(std::lround(wanted))), minimum);
        target /= new_exposure;
    }
    int32_t new_gain = gain_;
    if (gain_range_) {
        const int32_t minimum = gain_range_->minimum;
        const double max_factor =
                gain_model_.Factor(gain_range_->maximum, minimum).value_or(1.0);
        const double factor = std::clamp(target, 1.0, max_factor);
        const int32_t step = std::max(gain_range_->step, 1);
        new_gain = minimum + (gain_model_.Value(factor, minimum) - minimum) / step * step;
        new_gain = std::clamp(new_gain, minimum, gain_range_->maximum);
        target /= gain_model_.Factor(new_gain, minimum).value_or(1.0);
    }
    // Without sensor controls digital gain may also go below 1.
    const double max_digital = low_light_boost_ ? kMaxLowLightDigitalGain : kMaxDigitalGain;
    const double min_digital = exposure_range_ || gain_range_ ? 1.0 : 1.0 / max_digital;
    params_.digital_gain = std::clamp(target, min_digital, max_digital);

    bool changed = false;
    if (exposure_range_ && new_exposure != exposure_) {
        if (SetExposureLines(new_exposure)) changed = true;
    }
    if (gain_range_ && new_gain != gain_) {
        if (sensor_->SetControl(gain_id_, new_gain)) {
            gain_ = new_gain;
            params_.analogue_gain = gain_model_.Factor(gain_, gain_range_->minimum).value_or(1.0);
            changed = true;
        }
    }
    if (changed) settle_frames_ = kSettleFrames;
    return changed || std::abs(params_.digital_gain - old_digital) > 1e-3;
}

}  // namespace aidl::android::hardware::camera::mainline
