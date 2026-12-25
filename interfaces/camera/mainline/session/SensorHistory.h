/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>

namespace aidl::android::hardware::camera::mainline {

// Remembers what the sensor was set to and when, to tell which settings a
// frame was exposed with: sensors take new ones over when a frame starts, for
// the exposure of the next one.
class SensorHistory {
  public:
    struct State {
        // Not set if the sensor does not have the control.
        std::optional<int32_t> exposure_lines;
        double analogue_gain = 1.0;
        int64_t frame_duration_ns = 0;

        bool operator==(const State&) const = default;
    };

    // Streaming starts with `state`.
    void Start(const State& state) {
        entries_.clear();
        entries_.push_back({0, state});
        last_end_ns_ = 0;
    }

    // `state` was set by `now_ns`.
    void Set(const State& state, int64_t now_ns) {
        if (!entries_.empty() && entries_.back().state == state) return;
        entries_.push_back({now_ns, state});
        if (entries_.size() > kEntries) entries_.pop_front();
    }

    // The settings of frame number `sequence`, read out until `end_ns`, which
    // took `readout_ns`. For every frame, in order.
    const State& Frame(uint32_t sequence, int64_t end_ns, int64_t readout_ns) {
        const int64_t old_ns = entries_.front().state.frame_duration_ns;
        const int64_t new_ns = entries_.back().state.frame_duration_ns;
        // Frames in between may have been lost, and not all drivers count them.
        const bool next = last_end_ns_ > 0 && sequence == last_sequence_ + 1 &&
                          end_ns - last_end_ns_ < std::max(old_ns, new_ns) * 3 / 2;
        const int64_t last_ns = next ? last_end_ns_ : end_ns - new_ns;
        last_end_ns_ = end_ns;
        last_sequence_ = sequence;
        const int64_t taken_over_ns = last_ns - readout_ns;
        while (entries_.size() > 1 && entries_[1].set_ns < taken_over_ns) entries_.pop_front();
        return entries_.front().state;
    }

  private:
    static constexpr size_t kEntries = 32;

    struct Entry {
        int64_t set_ns;
        State state;
    };

    std::deque<Entry> entries_ = {{0, {}}};
    int64_t last_end_ns_ = 0;
    uint32_t last_sequence_ = 0;
};

}  // namespace aidl::android::hardware::camera::mainline
