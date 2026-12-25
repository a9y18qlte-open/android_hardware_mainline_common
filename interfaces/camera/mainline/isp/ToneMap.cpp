/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#include "isp/ToneMap.h"

#include <algorithm>
#include <cmath>

#include "isp/SoftIsp.h"

namespace aidl::android::hardware::camera::mainline {

namespace {

constexpr int kLinearMax = (1 << 14) - 1;

// How fast the lift fades towards white.
constexpr double kLiftExponent = 0.7;

// Mean (of the logarithm of the) luminance of the darker half of a scene that
// needs no lift.
constexpr double kDarkHalf = 0.055;
// Zones are not taken to be darker than this.
constexpr double kDarkest = 1e-3;
// Largest noise the lift may cause in the darker half (linear).
constexpr double kMaxNoise = 0.03;

// In steps of the 8 bits the hardware ISP keeps: the noise of dark areas from
// which on the curve may lift them by more than kBandedLift, and how much more
// it may for every step of noise.
constexpr double kCurveSteps = 240.0;
constexpr double kDarkArea = 0.01;
constexpr double kHidingNoise = 0.15;
constexpr double kBandedLift = 1.5;
constexpr double kLiftPerNoise = 6.0;

// The guided filter: its radius in cells, and the variance (in stops squared)
// at which an area counts as an edge.
constexpr int kRadius = 6;
constexpr float kEdgeVariance = 0.6f;
// Contrast within an area is raised by this share, as the lift lowers that
// between areas.
constexpr int kDetailShift = 2;

void BoxBlur(std::vector<float>* values, int columns, int rows, int radius) {
    std::vector<float> line(std::max(columns, rows));
    const auto blur = [&](float* data, int count, int stride) {
        double sum = 0.0;
        int samples = 0;
        for (int i = 0; i < std::min(radius, count); ++i, ++samples) sum += data[i * stride];
        for (int i = 0; i < count; ++i) {
            if (i + radius < count) {
                sum += data[(i + radius) * stride];
                ++samples;
            }
            if (i - radius - 1 >= 0) {
                sum -= data[(i - radius - 1) * stride];
                --samples;
            }
            line[i] = static_cast<float>(sum / samples);
        }
        for (int i = 0; i < count; ++i) data[i * stride] = line[i];
    };
    for (int y = 0; y < rows; ++y) blur(values->data() + static_cast<size_t>(y) * columns, columns, 1);
    for (int x = 0; x < columns; ++x) blur(values->data() + x, rows, columns);
}

}  // namespace

double LiftGain(double luminance, double lift) {
    if (lift <= 1.0) return 1.0;
    return lift / (1.0 + (lift - 1.0) * std::pow(std::clamp(luminance, 0.0, 1.0), kLiftExponent));
}

double WantedShadowLift(const IspStats& stats, double red_gain, double blue_gain,
                        double digital_gain, double analogue_gain, const NoiseModel& noise,
                        double scale) {
    if (!stats.valid) return 1.0;
    std::vector<double> luminances;
    for (const IspZone& zone : stats.zones) {
        luminances.push_back((0.299 * zone.red * red_gain + 0.587 * zone.green +
                              0.114 * zone.blue * blue_gain) *
                             digital_gain);
    }
    const size_t half = luminances.size() / 2;
    if (half == 0) return 1.0;
    std::nth_element(luminances.begin(), luminances.begin() + half, luminances.end());
    double logs = 0.0;
    for (size_t i = 0; i < half; ++i) logs += std::log(std::clamp(luminances[i], kDarkest, 1.0));
    const double mean = std::exp(logs / half);
    const double lift = kDarkHalf * std::max(scale, 1.0) / mean;

    const double gain = std::max(analogue_gain, 1.0);
    const double sample = mean / std::max(digital_gain, 1.0);
    const double sigma =
            digital_gain * std::sqrt(noise.shot * gain * sample + noise.read * gain * gain);
    return std::clamp(std::min(lift, kMaxNoise / sigma), 1.0, kMaxShadowLift);
}

double CurveLift(double lift, double analogue_gain, const NoiseModel& noise) {
    const double gain = std::max(analogue_gain, 1.0);
    const double steps =
            kCurveSteps * std::sqrt(noise.shot * gain * kDarkArea + noise.read * gain * gain);
    return std::min(lift, kBandedLift + kLiftPerNoise * std::max(steps - kHidingNoise, 0.0));
}

void LocalToneMap::Build(const std::vector<float>& luminance, int columns, int rows, double lift) {
    active_ = lift > 1.0 && columns >= 2 && rows >= 2 &&
              luminance.size() >= static_cast<size_t>(columns) * rows;
    if (!active_) return;
    columns_ = columns;
    rows_ = rows;

    const size_t cells = static_cast<size_t>(columns) * rows;
    std::vector<float> mean(cells), square(cells);
    for (size_t i = 0; i < cells; ++i) {
        const float value = std::max(std::log2(std::max(luminance[i], 1e-6f)),
                                     static_cast<float>(-kStops));
        mean[i] = value;
        square[i] = value * value;
    }
    BoxBlur(&mean, columns, rows, kRadius);
    BoxBlur(&square, columns, rows, kRadius);
    weight_.resize(cells);
    offset_.resize(cells);
    for (size_t i = 0; i < cells; ++i) {
        const float variance = std::max(square[i] - mean[i] * mean[i], 0.0f);
        weight_[i] = variance / (variance + kEdgeVariance);
        offset_[i] = mean[i] * (1.0f - weight_[i]);
    }
    BoxBlur(&weight_, columns, rows, kRadius);
    BoxBlur(&offset_, columns, rows, kRadius);

    if (log_.empty()) {
        log_.resize(kLinearMax + 1);
        for (int i = 0; i <= kLinearMax; ++i) {
            log_[i] = static_cast<int16_t>(std::lround(
                    std::log2(std::max(i, 1) / static_cast<double>(kLinearMax)) * kLogOne));
        }
    }
    constexpr double kGainOne = 1 << kGainShift;
    gain_.resize(kStops * kLogOne + 1);
    for (size_t i = 0; i < gain_.size(); ++i) {
        const double level = std::exp2(static_cast<double>(i) / kLogOne - kStops);
        gain_[i] = static_cast<int16_t>(std::lround(std::log2(LiftGain(level, lift)) * kLogOne));
    }
    if (power_.empty()) {
        power_.resize(2 * kStops * kLogOne);
        for (size_t i = 0; i < power_.size(); ++i) {
            const double stops = static_cast<double>(i) / kLogOne - kStops;
            power_[i] = static_cast<uint16_t>(
                    std::min(std::lround(std::exp2(stops) * kGainOne), 65535L));
        }
    }
    const double power = std::max(4.0, 1.5 * lift);
    limit_.resize(kLinearMax + 1);
    for (int i = 0; i <= kLinearMax; ++i) {
        const double level = std::max(i, 1) / static_cast<double>(kLinearMax);
        limit_[i] = static_cast<uint16_t>(
                std::lround((1.0 - std::pow(1.0 - level, power)) / level * kGainOne));
    }
}

void LocalToneMap::RowCoefficients(double row, double first, double step, int width,
                                   int32_t* weights, int32_t* offsets) const {
    // Q8 weights; offsets in Q8 of kLogOne units, from the darkest one.
    const double y = std::clamp(row, 0.0, rows_ - 1.0);
    const int top = std::min(static_cast<int>(y), rows_ - 2);
    const float lower = static_cast<float>(y - top);
    std::vector<float> weight(columns_), offset(columns_);
    const size_t base = static_cast<size_t>(top) * columns_;
    for (int x = 0; x < columns_; ++x) {
        const size_t i = base + x;
        weight[x] = (weight_[i] + (weight_[i + columns_] - weight_[i]) * lower) * 256.0f;
        offset[x] = (offset_[i] + (offset_[i + columns_] - offset_[i]) * lower + kStops) *
                    (256.0f * kLogOne);
    }
    for (int x = 0; x < width; ++x) {
        const float position =
                std::clamp(static_cast<float>(first + x * step), 0.0f, columns_ - 1.0f);
        const int left = std::min(static_cast<int>(position), columns_ - 2);
        const float share = position - left;
        weights[x] = static_cast<int32_t>(weight[left] + (weight[left + 1] - weight[left]) * share);
        offsets[x] = static_cast<int32_t>(offset[left] + (offset[left + 1] - offset[left]) * share);
    }
}

void LocalToneMap::RowGains(const int16_t* luminance, const int16_t* largest,
                            const int32_t* weights, const int32_t* offsets, int width,
                            uint16_t* gains) const {
    constexpr int kLast = kStops * kLogOne;
    constexpr int kMaxDetail = kLogOne;
    const int16_t* log = log_.data();
    const int16_t* gain = gain_.data();
    const uint16_t* power = power_.data() + kLast;
    const uint16_t* limit = limit_.data();
    for (int x = 0; x < width; ++x) {
        const int pixel = log[std::max<int>(luminance[x], 0)];
        const int area = std::clamp((weights[x] * pixel + offsets[x]) >> 8, 0, kLast);
        const int detail = std::clamp(pixel + kLast - area, -kMaxDetail, kMaxDetail);
        gains[x] = std::min(power[gain[area] + (detail >> kDetailShift)],
                            limit[std::max<int>(largest[x], 0)]);
    }
}

}  // namespace aidl::android::hardware::camera::mainline
