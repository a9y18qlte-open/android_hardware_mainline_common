/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#include "stab/GyroTrack.h"

#include <chrono>
#include <algorithm>
#include <iterator>

namespace aidl::android::hardware::camera::mainline {

void GyroTrack::Add(int64_t time_ns, const Vector3& rate) {
    {
        std::lock_guard<std::mutex> lock(lock_);
        if (!samples_.empty()) {
            const int64_t step_ns = time_ns - samples_.back().time_ns;
            if (step_ns <= 0 || step_ns > kMaxGapNs) samples_.clear();
        }
        Sample sample = {time_ns, rate, {}};
        if (!samples_.empty()) {
            const Sample& last = samples_.back();
            const double half = (time_ns - last.time_ns) * 0.5e-9;
            sample.orientation =
                    (last.orientation * Rotation::FromVector((last.rate + rate) * half))
                            .Normalized();
        }
        samples_.push_back(sample);
        while (samples_.front().time_ns < time_ns - kKeptNs) samples_.pop_front();
    }
    added_.notify_all();
}

void GyroTrack::Clear() {
    std::lock_guard<std::mutex> lock(lock_);
    samples_.clear();
}

bool GyroTrack::WaitFor(int64_t time_ns, int64_t timeout_ns) {
    std::unique_lock<std::mutex> lock(lock_);
    return added_.wait_for(lock, std::chrono::nanoseconds(timeout_ns), [&] {
        return !samples_.empty() && samples_.back().time_ns >= time_ns;
    });
}

bool GyroTrack::Covers(int64_t from_ns, int64_t to_ns) const {
    std::lock_guard<std::mutex> lock(lock_);
    return !samples_.empty() && samples_.front().time_ns <= from_ns &&
           samples_.back().time_ns >= to_ns;
}

Rotation GyroTrack::At(int64_t time_ns) const {
    std::lock_guard<std::mutex> lock(lock_);
    if (samples_.empty()) return {};
    const auto next = std::upper_bound(
            samples_.begin(), samples_.end(), time_ns,
            [](int64_t time, const Sample& sample) { return time < sample.time_ns; });
    if (next == samples_.begin()) return samples_.front().orientation;
    const auto last = std::prev(next);
    if (next == samples_.end()) return last->orientation;
    // The rate changes evenly in between.
    const double span = static_cast<double>(next->time_ns - last->time_ns);
    const double share = (time_ns - last->time_ns) / span;
    const Vector3 rate = last->rate + (next->rate - last->rate) * (share / 2);
    return (last->orientation * Rotation::FromVector(rate * (share * span * 1e-9))).Normalized();
}

}  // namespace aidl::android::hardware::camera::mainline
