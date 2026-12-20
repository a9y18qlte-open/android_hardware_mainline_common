/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "MainlineCamera_Af"

#include "isp/Autofocus.h"

#include <linux/videodev2.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>

#include <android-base/logging.h>
#include <system/camera_metadata.h>

namespace aidl::android::hardware::camera::mainline {

namespace {

// Luma differences (8 bit) below this are noise.
constexpr int32_t kNoiseFloor = 2;

ControlDevice* UsableLens(ControlDevice* lens) {
    if (lens == nullptr) return nullptr;
    const auto range = lens->GetControlRange(V4L2_CID_FOCUS_ABSOLUTE);
    if (!range.has_value() || range->maximum <= range->minimum) return nullptr;
    return lens;
}

}  // namespace

int32_t FocusMeasureScale(int32_t width) {
    return std::max(1, (width + kFocusMeasureWidth / 2) / kFocusMeasureWidth);
}

double FocusMeasure(const I420Image& image, const Rect& window) {
    const int32_t scale = FocusMeasureScale(image.width());
    const int32_t x0 = std::clamp(window.x, 0, image.width());
    const int32_t y0 = std::clamp(window.y, 0, image.height());
    const int32_t columns = (std::clamp(window.x + window.width, x0, image.width()) - x0) / scale;
    const int32_t rows = (std::clamp(window.y + window.height, y0, image.height()) - y0) / scale;
    if (columns < 2 || rows < 2) return 0.0;

    // Sums of scale x scale blocks.
    std::vector<int32_t> blocks(static_cast<size_t>(columns) * rows, 0);
    for (int32_t row = 0; row < rows; ++row) {
        int32_t* out = blocks.data() + static_cast<size_t>(row) * columns;
        for (int32_t dy = 0; dy < scale; ++dy) {
            const uint8_t* in =
                    image.y() + static_cast<size_t>(y0 + row * scale + dy) * image.y_stride() + x0;
            for (int32_t column = 0; column < columns; ++column) {
                int32_t sum = 0;
                for (int32_t dx = 0; dx < scale; ++dx) sum += in[dx];
                out[column] += sum;
                in += scale;
            }
        }
    }
    return FocusMeasure(blocks, columns, rows, scale);
}

double FocusMeasure(const std::vector<int32_t>& blocks, int32_t columns, int32_t rows,
                    int32_t scale, double noise) {
    if (columns < 2 || rows < 2 || blocks.size() < static_cast<size_t>(columns) * rows) {
        return 0.0;
    }
    const auto floor = static_cast<int32_t>(std::lround(kNoiseFloor * noise * scale * scale));
    int64_t total = 0;
    int64_t gradient = 0;
    for (int32_t row = 0; row < rows; ++row) {
        const int32_t* line = blocks.data() + static_cast<size_t>(row) * columns;
        const int32_t* below = line + columns;
        for (int32_t column = 0; column < columns; ++column) {
            total += line[column];
            if (column + 1 < columns) {
                gradient += std::max(std::abs(line[column + 1] - line[column]) - floor, 0);
            }
            if (row + 1 < rows) {
                gradient += std::max(std::abs(below[column] - line[column]) - floor, 0);
            }
        }
    }
    const int64_t pairs = static_cast<int64_t>(rows) * (columns - 1) +
                          static_cast<int64_t>(rows - 1) * columns;
    const double mean = static_cast<double>(total) / (static_cast<int64_t>(rows) * columns);
    return static_cast<double>(gradient) / pairs / std::max(mean, 1.0);
}

Autofocus::Autofocus(ControlDevice* lens, std::optional<FocusRange> range,
                     std::optional<int64_t> settle_ns)
    : lens_(UsableLens(lens)), state_(ANDROID_CONTROL_AF_STATE_INACTIVE) {
    settle_ns_ = settle_ns.value_or(kSettleNs);
    if (lens_ == nullptr) return;
    const auto control = lens_->GetControlRange(V4L2_CID_FOCUS_ABSOLUTE);
    minimum_ = control->minimum;
    maximum_ = control->maximum;
    range_ = range.value_or(FocusRange{minimum_, maximum_});
    range_.infinity = std::clamp(range_.infinity, minimum_, maximum_);
    range_.macro = std::clamp(range_.macro, minimum_, maximum_);
    position_ = std::clamp(lens_->GetControl(V4L2_CID_FOCUS_ABSOLUTE).value_or(minimum_),
                           minimum_, maximum_);
}

bool Autofocus::Continuous() const {
    return mode_ == ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE ||
           mode_ == ANDROID_CONTROL_AF_MODE_CONTINUOUS_VIDEO;
}

void Autofocus::Apply(const Request& request, int64_t now_ns) {
    if (lens_ == nullptr) {
        mode_ = request.mode;
        return;
    }
    cancelled_ = false;

    if (request.mode != mode_) {
        mode_ = request.mode;
        region_ = request.region;
        StopScan();
        phase_ = Phase::kIdle;
        locked_ = false;
        lock_after_scan_ = false;
        state_ = ANDROID_CONTROL_AF_STATE_INACTIVE;
        if (Continuous()) {
            StartScan(now_ns);
            state_ = ANDROID_CONTROL_AF_STATE_PASSIVE_SCAN;
        }
    } else if (!(request.region == region_)) {
        region_ = request.region;
        if (Continuous() && !locked_ && !lock_after_scan_) {
            StartScan(now_ns);
            state_ = ANDROID_CONTROL_AF_STATE_PASSIVE_SCAN;
        }
    }

    switch (mode_) {
        case ANDROID_CONTROL_AF_MODE_AUTO:
        case ANDROID_CONTROL_AF_MODE_MACRO:
            if (request.trigger == ANDROID_CONTROL_AF_TRIGGER_START) {
                StartScan(now_ns);
                state_ = ANDROID_CONTROL_AF_STATE_ACTIVE_SCAN;
            } else if (request.trigger == ANDROID_CONTROL_AF_TRIGGER_CANCEL) {
                StopScan();
                state_ = ANDROID_CONTROL_AF_STATE_INACTIVE;
            }
            break;
        case ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE:
        case ANDROID_CONTROL_AF_MODE_CONTINUOUS_VIDEO:
            if (request.trigger == ANDROID_CONTROL_AF_TRIGGER_START) {
                if (moving() && mode_ == ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE) {
                    lock_after_scan_ = true;
                } else {
                    if (moving()) {
                        StopScan();
                        focused_ = false;
                    }
                    locked_ = true;
                    state_ = focused_ ? ANDROID_CONTROL_AF_STATE_FOCUSED_LOCKED
                                      : ANDROID_CONTROL_AF_STATE_NOT_FOCUSED_LOCKED;
                }
            } else if (request.trigger == ANDROID_CONTROL_AF_TRIGGER_CANCEL) {
                locked_ = false;
                lock_after_scan_ = false;
                state_ = ANDROID_CONTROL_AF_STATE_INACTIVE;
                cancelled_ = true;
                StartScan(now_ns);
            }
            break;
        default:
            // OFF, EDOF: manual focus.
            phase_ = Phase::kIdle;
            state_ = ANDROID_CONTROL_AF_STATE_INACTIVE;
            Move(ToPosition(request.distance), now_ns);
            break;
    }
}

void Autofocus::Update(double sharpness, int64_t frame_ns, int64_t interval_ns, int64_t now_ns,
                       std::optional<int64_t> window_exposed_ns) {
    if (lens_ == nullptr) return;
    if (moving() && Continuous() && !cancelled_ &&
        state_ == ANDROID_CONTROL_AF_STATE_INACTIVE) {
        state_ = ANDROID_CONTROL_AF_STATE_PASSIVE_SCAN;
    }
    // Whether the frame may end before it started is unknown: it has to
    // start a whole frame after the lens settled.
    if (window_exposed_ns.has_value()) {
        if (*window_exposed_ns < moved_ns_ + settle_ns_) return;
    } else {
        const int64_t start_ns = frame_ns > 0 ? frame_ns : now_ns - interval_ns;
        if (start_ns < moved_ns_ + settle_ns_ + interval_ns) return;
    }

    switch (phase_) {
        case Phase::kCoarse: {
            samples_.push_back({position_, sharpness});
            double best = 0.0;
            for (const auto& sample : samples_) best = std::max(best, sample.sharpness);
            if (sharpness >= best) {
                drops_ = 0;
            } else if (sharpness < kPeakFall * best) {
                drops_ = 2;
            } else if (sharpness < kPeakDrop * best) {
                ++drops_;
            } else {
                drops_ = 0;
            }
            if (drops_ >= 2 || next_target_ >= targets_.size()) {
                // Around the best position, between its coarse neighbours.
                const auto peak = std::max_element(
                        samples_.begin(), samples_.end(),
                        [](const Sample& a, const Sample& b) { return a.sharpness < b.sharpness; });
                const int32_t coarse = targets_.size() > 1 ? std::abs(targets_[1] - targets_[0]) : 1;
                const int32_t fine = std::max(1, coarse / kFineSteps);
                targets_.clear();
                for (int i = -(kFineSteps - 1); i < kFineSteps; ++i) {
                    const int32_t position = std::clamp(peak->position + i * fine, minimum_, maximum_);
                    const bool sampled = std::any_of(
                            samples_.begin(), samples_.end(),
                            [&](const Sample& sample) { return sample.position == position; });
                    if (!sampled && std::find(targets_.begin(), targets_.end(), position) ==
                                            targets_.end()) {
                        targets_.push_back(position);
                    }
                }
                next_target_ = 0;
                phase_ = Phase::kFine;
            }
            Step(now_ns);
            break;
        }
        case Phase::kFine:
            samples_.push_back({position_, sharpness});
            Step(now_ns);
            break;
        case Phase::kFocused:
        case Phase::kChanged:
            Monitor(sharpness, now_ns);
            break;
        case Phase::kIdle:
            break;
    }
}

float Autofocus::distance() const {
    if (lens_ == nullptr || range_.macro == range_.infinity) return 0.0f;
    const float share = static_cast<float>(position_ - range_.infinity) /
                        static_cast<float>(range_.macro - range_.infinity);
    return std::clamp(share, 0.0f, 1.0f) * kMacroDiopters;
}

void Autofocus::StartScan(int64_t now_ns) {
    const int32_t span = range_.macro - range_.infinity;
    // A little beyond both ends: gravity shifts the lens with the
    // orientation of the camera.
    const int32_t first = std::clamp(range_.infinity - span / 10, minimum_, maximum_);
    const int32_t last = std::clamp(range_.macro + span / 10, minimum_, maximum_);
    const int32_t step = (last - first) / kCoarseSteps;
    targets_.clear();
    if (step == 0) {
        targets_.push_back(first);
    } else {
        for (int32_t position = first; step > 0 ? position <= last : position >= last;
             position += step) {
            targets_.push_back(position);
        }
    }
    next_target_ = 0;
    samples_.clear();
    drops_ = 0;
    focused_ = false;
    reference_.reset();
    phase_ = Phase::kCoarse;
    Step(now_ns);
}

void Autofocus::StopScan() {
    if (moving()) phase_ = Phase::kIdle;
}

void Autofocus::Step(int64_t now_ns) {
    if (next_target_ < targets_.size()) {
        Move(targets_[next_target_++], now_ns);
    } else if (phase_ == Phase::kFine || targets_.empty()) {
        FinishScan(now_ns);
    }
}

void Autofocus::FinishScan(int64_t now_ns) {
    double best = 0.0;
    double dullest = 0.0;
    int32_t position = position_;
    for (const auto& sample : samples_) {
        if (sample.sharpness > best) {
            best = sample.sharpness;
            position = sample.position;
        }
        if (dullest == 0.0 || sample.sharpness < dullest) dullest = sample.sharpness;
    }
    focused_ = best >= kMinSharpness && best >= kMinContrast * dullest;
    if (focused_) position = PeakPosition(position);
    if (!focused_) {
        // About a metre away: most of a scene is acceptably sharp.
        position = ToPosition(1.0f);
    }
    LOG(DEBUG) << "scan: " << samples_.size() << " positions, best " << position << " ("
               << best << " vs " << dullest << ")" << (focused_ ? "" : ", no peak");
    Move(position, now_ns);
    phase_ = Phase::kFocused;
    reference_.reset();
    count_ = 0;

    if (!Continuous()) {
        state_ = focused_ ? ANDROID_CONTROL_AF_STATE_FOCUSED_LOCKED
                          : ANDROID_CONTROL_AF_STATE_NOT_FOCUSED_LOCKED;
    } else if (lock_after_scan_ || locked_) {
        lock_after_scan_ = false;
        locked_ = true;
        state_ = focused_ ? ANDROID_CONTROL_AF_STATE_FOCUSED_LOCKED
                          : ANDROID_CONTROL_AF_STATE_NOT_FOCUSED_LOCKED;
    } else {
        state_ = focused_ ? ANDROID_CONTROL_AF_STATE_PASSIVE_FOCUSED
                          : ANDROID_CONTROL_AF_STATE_PASSIVE_UNFOCUSED;
    }
}

int32_t Autofocus::PeakPosition(int32_t best) const {
    const Sample* left = nullptr;
    const Sample* right = nullptr;
    const Sample* top = nullptr;
    for (const auto& sample : samples_) {
        if (sample.position == best) {
            top = &sample;
        } else if (sample.position < best) {
            if (left == nullptr || sample.position > left->position) left = &sample;
        } else if (right == nullptr || sample.position < right->position) {
            right = &sample;
        }
    }
    if (top == nullptr || left == nullptr || right == nullptr || left->sharpness <= 0.0 ||
        right->sharpness <= 0.0) {
        return best;
    }
    const double x0 = left->position - best;
    const double x2 = right->position - best;
    const double y0 = std::log(left->sharpness / top->sharpness);
    const double y2 = std::log(right->sharpness / top->sharpness);
    // y = a x^2 + b x through (x0, y0), (0, 0), (x2, y2).
    const double a = (y0 / x0 - y2 / x2) / (x0 - x2);
    const double b = y0 / x0 - a * x0;
    if (a >= 0.0) return best;
    const double vertex = std::clamp(-b / (2 * a), x0 / 2, x2 / 2);
    return best + static_cast<int32_t>(std::lround(vertex));
}

void Autofocus::Monitor(double sharpness, int64_t now_ns) {
    if (!Continuous() || locked_) return;
    if (phase_ == Phase::kFocused) {
        if (!reference_.has_value()) {
            reference_ = sharpness;
            count_ = 0;
            return;
        }
        const double change = std::abs(sharpness / std::max(*reference_, 1e-9) - 1.0);
        if (change > kChangedRatio) {
            if (++count_ >= kChangedFrames) {
                phase_ = Phase::kChanged;
                count_ = 0;
                last_ = sharpness;
            }
        } else {
            count_ = 0;
            *reference_ += (sharpness - *reference_) * 0.1;
        }
        return;
    }
    // Phase::kChanged: wait for the scene to settle.
    const double change = std::abs(sharpness / std::max(last_, 1e-9) - 1.0);
    count_ = change < kSettledChange ? count_ + 1 : 0;
    last_ = sharpness;
    if (count_ >= kSettledFrames) {
        StartScan(now_ns);
        state_ = ANDROID_CONTROL_AF_STATE_PASSIVE_SCAN;
    }
}

void Autofocus::Move(int32_t position, int64_t now_ns) {
    position = std::clamp(position, minimum_, maximum_);
    if (position == position_) return;
    if (!lens_->SetControl(V4L2_CID_FOCUS_ABSOLUTE, position)) return;
    position_ = position;
    moved_ns_ = now_ns;
    LOG(VERBOSE) << "lens at " << position;
}

int32_t Autofocus::ToPosition(float diopters) const {
    const float share = std::clamp(diopters / kMacroDiopters, 0.0f, 1.0f);
    return std::clamp(
            range_.infinity +
                    static_cast<int32_t>(std::lround(share * (range_.macro - range_.infinity))),
            minimum_, maximum_);
}

}  // namespace aidl::android::hardware::camera::mainline
