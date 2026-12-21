/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "MainlineCamera_Af"

#include "isp/Autofocus.h"

#include <linux/videodev2.h>

#include <algorithm>
#include <chrono>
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

bool RegionChanged(const Rect& a, const Rect& b) {
    const bool a_empty = a.width <= 0 || a.height <= 0;
    const bool b_empty = b.width <= 0 || b.height <= 0;
    if (a_empty != b_empty) return true;
    if (a_empty) return false;
    const int64_t max_w = std::max(a.width, b.width);
    const int64_t max_h = std::max(a.height, b.height);
    if (std::abs(a.width - b.width) * 10 >= max_w ||
        std::abs(a.height - b.height) * 10 >= max_h) {
        return true;
    }
    const int64_t dx2 = std::abs((2LL * a.x + a.width) - (2LL * b.x + b.width));
    const int64_t dy2 = std::abs((2LL * a.y + a.height) - (2LL * b.y + b.height));
    return dx2 * 10 >= max_w || dy2 * 10 >= max_h;
}

bool HasPeak(double best, double dullest) {
    return (best >= Autofocus::kMinSharpness && best >= Autofocus::kMinContrast * dullest) ||
           (best >= Autofocus::kMinLowContrastSharpness &&
            best >= Autofocus::kStrongContrast * dullest) ||
           (best >= Autofocus::kMinDimSharpness &&
            best >= Autofocus::kDimContrast * dullest);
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
    effective_settle_ns_ = settle_ns_;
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
        const uint8_t previous_mode = mode_;
        mode_ = request.mode;
        region_ = request.region;
        StopScan();
        locked_ = false;
        lock_after_scan_ = false;
        if (Continuous() &&
            (previous_mode == ANDROID_CONTROL_AF_MODE_AUTO ||
             previous_mode == ANDROID_CONTROL_AF_MODE_MACRO) &&
            positioned_) {
            FinishFocus(now_ns);
        } else {
            phase_ = Phase::kIdle;
            state_ = ANDROID_CONTROL_AF_STATE_INACTIVE;
            if (Continuous()) {
                StartScan(now_ns, "mode");
                state_ = ANDROID_CONTROL_AF_STATE_PASSIVE_SCAN;
            }
        }
    } else if (RegionChanged(request.region, region_)) {
        region_ = request.region;
        if (Continuous() && !locked_ && !lock_after_scan_) {
            if (positioned_) {
                StartHillClimb(now_ns, "region");
            } else {
                StartScan(now_ns, "region");
            }
            state_ = ANDROID_CONTROL_AF_STATE_PASSIVE_SCAN;
        }
    }

    switch (mode_) {
        case ANDROID_CONTROL_AF_MODE_AUTO:
        case ANDROID_CONTROL_AF_MODE_MACRO:
            if (request.trigger == ANDROID_CONTROL_AF_TRIGGER_START) {
                if (positioned_) {
                    StartHillClimb(now_ns, "trigger");
                } else {
                    StartScan(now_ns, "trigger");
                }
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
                if (focused_) {
                    StartHillClimb(now_ns, "cancel");
                } else {
                    StartScan(now_ns, "cancel");
                }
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
                       std::optional<int64_t> window_exposed_ns, const SceneHint& scene) {
    if (lens_ == nullptr) return;
    if (moving() && Continuous() && !cancelled_ &&
        state_ == ANDROID_CONTROL_AF_STATE_INACTIVE) {
        state_ = ANDROID_CONTROL_AF_STATE_PASSIVE_SCAN;
    }
    if (window_exposed_ns.has_value()) {
        if (*window_exposed_ns < moved_ns_ + effective_settle_ns_) return;
    } else {
        const int64_t start_ns = frame_ns > 0 ? frame_ns : now_ns - interval_ns;
        if (start_ns < moved_ns_ + effective_settle_ns_ + interval_ns) return;
    }

    switch (phase_) {
        case Phase::kCoarse: {
            samples_.push_back({position_, sharpness});
            double best = 0.0;
            for (const auto& sample : samples_) best = std::max(best, sample.sharpness);
            const bool falling =
                    samples_.size() >= 2 && sharpness < samples_[samples_.size() - 2].sharpness;
            if (sharpness >= best) {
                drops_ = 0;
            } else if (sharpness < kPeakFall * best) {
                drops_ = 2;
            } else if (sharpness < kPeakDrop * best ||
                       (falling && best >= kMinLowContrastSharpness && sharpness < 0.85 * best)) {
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
                std::sort(targets_.begin(), targets_.end(), [this](int32_t a, int32_t b) {
                    return std::abs(a - position_) < std::abs(b - position_);
                });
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
        case Phase::kClimb:
            StepClimb(sharpness, now_ns);
            break;
        case Phase::kFocused:
        case Phase::kChanged:
            Monitor(sharpness, scene, now_ns);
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

void Autofocus::StartScan(int64_t now_ns, const char* reason) {
    const int32_t span = range_.macro - range_.infinity;
    int32_t first = std::clamp(range_.infinity - span / 10, minimum_, maximum_);
    int32_t last = std::clamp(range_.macro + span / 10, minimum_, maximum_);
    if (positioned_ && std::abs(position_ - last) < std::abs(position_ - first)) {
        std::swap(first, last);
    }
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
    LOG(DEBUG) << "scan start: " << reason;
    Step(now_ns);
}

void Autofocus::StartHillClimb(int64_t now_ns, const char* reason) {
    if (position_ < 0) {
        StartScan(now_ns, reason);
        return;
    }
    const int32_t span = std::abs(range_.macro - range_.infinity);
    climb_min_ = std::clamp(std::min(range_.infinity, range_.macro) - span / 10, minimum_, maximum_);
    climb_max_ = std::clamp(std::max(range_.infinity, range_.macro) + span / 10, minimum_, maximum_);
    climb_step_ = std::max(1, span / (2 * kCoarseSteps));
    climb_origin_ = std::clamp(position_, climb_min_, climb_max_);
    climb_dir_ = 0;
    climb_pos_ = climb_origin_;

    targets_.clear();
    targets_.push_back(climb_origin_);
    const int32_t minus = std::clamp(climb_origin_ - climb_step_, climb_min_, climb_max_);
    const int32_t plus = std::clamp(climb_origin_ + climb_step_, climb_min_, climb_max_);
    if (minus != climb_origin_) targets_.push_back(minus);
    if (plus != climb_origin_ && plus != minus) targets_.push_back(plus);

    next_target_ = 0;
    samples_.clear();
    drops_ = 0;
    reference_.reset();
    phase_ = Phase::kClimb;
    LOG(DEBUG) << "climb start: " << reason << " origin=" << climb_origin_
               << " step=" << climb_step_;
    Move(targets_[next_target_++], now_ns);
}

void Autofocus::StepClimb(double sharpness, int64_t now_ns) {
    samples_.push_back({position_, sharpness});
    if (climb_dir_ == 0) {
        if (next_target_ < targets_.size()) {
            Move(targets_[next_target_++], now_ns);
            return;
        }
        double s0 = 0.0;
        double sm = 0.0;
        double sp = 0.0;
        bool has_minus = false;
        bool has_plus = false;
        double s_max = 0.0;
        double s_min = 0.0;
        for (const auto& sample : samples_) {
            if (sample.position == climb_origin_) {
                s0 = sample.sharpness;
            } else if (sample.position < climb_origin_) {
                sm = sample.sharpness;
                has_minus = true;
            } else {
                sp = sample.sharpness;
                has_plus = true;
            }
            s_max = std::max(s_max, sample.sharpness);
            s_min = (s_min == 0.0) ? sample.sharpness : std::min(s_min, sample.sharpness);
        }
        const bool climb_ok =
                (s_max >= kMinSharpness && s_max >= kClimbMinGradient * s_min) ||
                (s_max >= kMinDimSharpness && s_max >= kDimClimbMinGradient * s_min);
        if (!climb_ok) {
            StartScan(now_ns, "climb-escalate");
            return;
        }
        const bool peak_at_origin = (!has_minus || s0 >= sm) && (!has_plus || s0 >= sp);
        if (peak_at_origin) {
            int32_t peak = PeakPosition(climb_origin_);
            if (std::abs(peak - climb_origin_) <= std::max(1, climb_step_ / 2)) {
                peak = climb_origin_;
            }
            FinishClimb(peak, s0, s_min, now_ns);
            return;
        }
        climb_dir_ = (has_plus && (!has_minus || sp >= sm)) ? climb_step_ : -climb_step_;
        climb_pos_ = climb_origin_ + climb_dir_;
        drops_ = 0;
        const int32_t next = std::clamp(climb_pos_ + climb_dir_, climb_min_, climb_max_);
        if (next == climb_pos_) {
            FinishClimb(climb_pos_, s_max, s_min, now_ns);
            return;
        }
        climb_pos_ = next;
        Move(climb_pos_, now_ns);
        return;
    }

    double best = 0.0;
    double dullest = 0.0;
    int32_t best_pos = position_;
    for (const auto& sample : samples_) {
        if (sample.sharpness > best) {
            best = sample.sharpness;
            best_pos = sample.position;
        }
        if (dullest == 0.0 || sample.sharpness < dullest) dullest = sample.sharpness;
    }
    if (sharpness >= best) {
        drops_ = 0;
    } else if (sharpness < kPeakFall * best) {
        drops_ = 2;
    } else if (sharpness < kPeakDrop * best) {
        ++drops_;
    } else {
        drops_ = 0;
    }
    const int32_t next = std::clamp(climb_pos_ + climb_dir_, climb_min_, climb_max_);
    if (drops_ >= 2 || next == climb_pos_) {
        const bool at_edge = best_pos == climb_min_ || best_pos == climb_max_;
        const bool peak_ok =
                (best >= kMinSharpness && (!at_edge || best >= kClimbMinGradient * dullest)) ||
                (!at_edge && best >= kMinDimSharpness && best >= kDimClimbPeakContrast * dullest) ||
                HasPeak(best, dullest);
        if (!peak_ok) {
            StartScan(now_ns, "climb-escalate");
            return;
        }
        FinishClimb(PeakPosition(best_pos), best, dullest, now_ns);
        return;
    }
    climb_pos_ = next;
    Move(climb_pos_, now_ns);
}

void Autofocus::StopScan() {
    if (moving()) phase_ = Phase::kIdle;
}

void Autofocus::Park() {
    if (lens_ == nullptr) return;
    StopScan();
    if (position_ != minimum_ && lens_->SetControl(V4L2_CID_FOCUS_ABSOLUTE, minimum_)) {
        position_ = minimum_;
    }
    positioned_ = false;
}

void Autofocus::Step(int64_t now_ns) {
    if (next_target_ < targets_.size()) {
        Move(targets_[next_target_++], now_ns);
    } else if (phase_ == Phase::kFine || targets_.empty()) {
        FinishScan(now_ns);
    }
}

void Autofocus::FinishFocus(int64_t now_ns) {
    phase_ = Phase::kFocused;
    focused_ns_ = std::max(now_ns, moved_ns_);
    reference_.reset();
    ref_sum_ = 0.0;
    ref_count_ = 0;
    ref_zones_sum_.fill(0.0);
    ref_zones_count_ = 0;
    has_ref_zones_ = false;
    ae_holdoff_ = 0;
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

void Autofocus::FinishClimb(int32_t position, double best, double dullest, int64_t now_ns) {
    focused_ = true;
    LOG(DEBUG) << "climb: " << samples_.size() << " positions, best " << position << " ("
               << best << " vs " << dullest << ")";
    Move(position, now_ns);
    effective_settle_ns_ = std::max(effective_settle_ns_, 2 * settle_ns_);
    FinishFocus(now_ns);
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
    focused_ = HasPeak(best, dullest);
    if (focused_) position = PeakPosition(position);
    if (!focused_) {
        // About a metre away: most of a scene is acceptably sharp.
        position = ToPosition(1.0f);
    }
    LOG(DEBUG) << "scan: " << samples_.size() << " positions, best " << position << " ("
               << best << " vs " << dullest << ")" << (focused_ ? "" : ", no peak");
    Move(position, now_ns);
    effective_settle_ns_ = std::max(effective_settle_ns_, 2 * settle_ns_);
    FinishFocus(now_ns);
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

void Autofocus::Monitor(double sharpness, const SceneHint& scene, int64_t now_ns) {
    if (!Continuous() || locked_) return;
    if (!scene.ae_settled) {
        ae_holdoff_ = kAeHoldoffFrames;
        count_ = 0;
        return;
    }
    if (ae_holdoff_ > 0) {
        --ae_holdoff_;
        count_ = 0;
        return;
    }
    if (!reference_.has_value()) {
        ref_sum_ += sharpness;
        if (scene.has_zones) {
            for (int i = 0; i < SceneHint::kZones; ++i) ref_zones_sum_[i] += scene.zones[i];
            ++ref_zones_count_;
        }
        if (++ref_count_ >= kRefFrames) {
            reference_ = ref_sum_ / ref_count_;
            if (ref_zones_count_ > 0) {
                for (int i = 0; i < SceneHint::kZones; ++i) {
                    ref_zones_[i] = ref_zones_sum_[i] / ref_zones_count_;
                }
                has_ref_zones_ = true;
            }
            count_ = 0;
            LOG(VERBOSE) << "monitor ref: " << *reference_ << " zones=" << has_ref_zones_;
        }
        return;
    }

    const bool compare_zones = scene.has_zones && has_ref_zones_;
    double zone_diff = 0.0;
    if (compare_zones) {
        for (int i = 0; i < SceneHint::kZones; ++i) {
            zone_diff += std::abs(scene.zones[i] - ref_zones_[i]);
        }
        zone_diff /= SceneHint::kZones;
    }

    if (phase_ == Phase::kFocused) {
        if (focused_) {
            if (sharpness >= *reference_) {
                count_ = 0;
                *reference_ += (sharpness - *reference_) * 0.2;
                if (compare_zones) {
                    for (int i = 0; i < SceneHint::kZones; ++i) {
                        ref_zones_[i] += (scene.zones[i] - ref_zones_[i]) * 0.1;
                    }
                }
                return;
            }
            const double drop = 1.0 - sharpness / std::max(*reference_, 1e-9);
            const bool triggered =
                    compare_zones
                            ? ((zone_diff >= kSceneChange && drop > kChangedRatio) ||
                               drop > kStillDropRatio)
                            : (drop > kChangedRatio);
            if (triggered) {
                if (++count_ >= kChangedFrames) {
                    phase_ = Phase::kChanged;
                    count_ = 0;
                    last_ = sharpness;
                    LOG(VERBOSE) << "monitor: changed drop=" << drop << " zdiff=" << zone_diff;
                }
            } else {
                count_ = 0;
            }
            return;
        }
        const bool detail_appeared =
                sharpness >= kMinSharpness && sharpness > *reference_ * (1.0 + kChangedRatio);
        const bool scene_shifted = compare_zones && zone_diff >= kSceneChange;
        if (detail_appeared || scene_shifted) {
            if (++count_ >= kChangedFrames) {
                phase_ = Phase::kChanged;
                count_ = 0;
                last_ = sharpness;
                LOG(VERBOSE) << "monitor: unfocused changed s=" << sharpness
                             << " zdiff=" << zone_diff;
            }
        } else {
            count_ = 0;
        }
        return;
    }

    if (focused_ && 1.0 - sharpness / std::max(*reference_, 1e-9) < kChangedRatio * 0.5) {
        phase_ = Phase::kFocused;
        count_ = 0;
        return;
    }
    const double change = std::abs(sharpness / std::max(last_, 1e-9) - 1.0);
    count_ = change < kSettledChange ? count_ + 1 : 0;
    last_ = sharpness;
    if (count_ >= kSettledFrames && now_ns - focused_ns_ >= kMinRescanIntervalNs) {
        if (focused_) {
            StartHillClimb(now_ns, "monitor-climb");
        } else {
            StartScan(now_ns, "monitor-full");
        }
        state_ = ANDROID_CONTROL_AF_STATE_PASSIVE_SCAN;
    }
}

void Autofocus::Move(int32_t position, int64_t now_ns) {
    position = std::clamp(position, minimum_, maximum_);
    if (position == position_) return;
    const auto start = std::chrono::steady_clock::now();
    if (!lens_->SetControl(V4L2_CID_FOCUS_ABSOLUTE, position)) return;
    const int64_t ioctl_ns =
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now() - start)
                    .count();
    const int32_t delta = position_ >= 0 ? std::abs(position - position_) : 0;
    const int32_t coarse_step = std::max(1, std::abs(range_.macro - range_.infinity) / kCoarseSteps);
    if (delta > coarse_step) {
        const int64_t scaled = settle_ns_ + settle_ns_ * (delta - coarse_step) / coarse_step;
        effective_settle_ns_ = std::min(scaled, std::max(2 * settle_ns_, int64_t{30'000'000}));
    } else {
        effective_settle_ns_ = settle_ns_;
    }
    position_ = position;
    positioned_ = true;
    moved_ns_ = now_ns + ioctl_ns;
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
