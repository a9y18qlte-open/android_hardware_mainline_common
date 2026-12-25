/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>

#include "stab/Rotation.h"

namespace aidl::android::hardware::camera::mainline {

// How the device has turned, from the samples of a gyroscope: the orientation
// of the device relative to that at the first sample. Thread safe.
//
// What the gyroscope adds while it does not turn is not removed: it is a slow
// turn like others, which stabilisation follows.
class GyroTrack {
  public:
    // Samples further apart than this do not tell the way in between.
    static constexpr int64_t kMaxGapNs = 100'000'000;

    // Adds the angular rate (rad/s about the axes of the device) at a time. After
    // a gap or with a time that is not later than the last one it starts anew.
    void Add(int64_t time_ns, const Vector3& rate);
    void Clear();

    // Waits until there are samples up to `time_ns`.
    bool WaitFor(int64_t time_ns, int64_t timeout_ns);
    // Whether the samples cover all of that time.
    bool Covers(int64_t from_ns, int64_t to_ns) const;
    // Orientation at a time; that of the first or last sample outside of them.
    Rotation At(int64_t time_ns) const;

  private:
    // Long enough for the frames that wait and the smoothing.
    static constexpr int64_t kKeptNs = 3'000'000'000;

    struct Sample {
        int64_t time_ns;
        Vector3 rate;
        Rotation orientation;
    };

    mutable std::mutex lock_;
    std::condition_variable added_;
    std::deque<Sample> samples_;
};

}  // namespace aidl::android::hardware::camera::mainline
