/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <cstdint>
#include <vector>

#include "isp/IspTuning.h"

namespace aidl::android::hardware::camera::mainline {

struct IspStats;

// Exposure keeps bright areas from clipping, which leaves the rest of a scene
// with a window or a lamp dark. Shadow lift makes up for it: the gain of the
// darkest areas, 1 for none. Brighter areas get less, white gets none.

// Largest shadow lift.
constexpr double kMaxShadowLift = 4.0;

// The gain for an area of that luminance (linear, 0-1).
double LiftGain(double luminance, double lift);

// The shadow lift a scene needs, from the statistics of a frame. `red_gain`,
// `blue_gain` and `digital_gain` are those of the ISP, `analogue_gain` that of
// the sensor: noise limits the lift.
double WantedShadowLift(const IspStats& stats, double red_gain, double blue_gain,
                        double digital_gain, double analogue_gain, const NoiseModel& noise,
                        double scale = 1.0);

// How much of a lift the tone curve of the preview and videos may do. The
// hardware ISP drops the low bits of the samples: without enough noise to hide
// that, more shows as bands.
double CurveLift(double lift, double analogue_gain, const NoiseModel& noise);

// Shadow lift by a gain that follows the brightness of areas, not that of
// pixels, and changes only at edges: detail keeps its contrast and
// gets a little more. An area's
// brightness comes from a guided filter on a coarse grid of the image.
class LocalToneMap {
  public:
    // Fixed point units of a stop of LogLuminance().
    static constexpr int kLogOne = 64;
    // Brightnesses go down to 2^-kStops.
    static constexpr int kStops = 14;
    static constexpr int kGainShift = 10;

    // `luminance` holds the mean linear luminance (0-1) of the cells of a grid,
    // row major.
    void Build(const std::vector<float>& luminance, int columns, int rows, double lift);

    // Prepares `weights` and `offsets` of the `width` pixels of a row, for
    // RowGains(). Positions are in cells: that of the row, of its first pixel,
    // and the distance of the pixels.
    void RowCoefficients(double row, double first, double step, int width, int32_t* weights,
                         int32_t* offsets) const;

    // Gains (kGainShift fraction bits) of a row of pixels, from their linear
    // luminance and largest colour (both 14 bit).
    void RowGains(const int16_t* luminance, const int16_t* largest, const int32_t* weights,
                  const int32_t* offsets, int width, uint16_t* gains) const;

    bool active() const { return active_; }

  private:
    bool active_ = false;
    int columns_ = 0;
    int rows_ = 0;
    // An area's log luminance is weight * the pixel's + offset.
    std::vector<float> weight_;
    std::vector<float> offset_;
    std::vector<int16_t> log_;
    // Gain by log luminance, in stops, and by stops, from -kStops on.
    std::vector<int16_t> gain_;
    std::vector<uint16_t> power_;
    // By the largest colour: more would clip it.
    std::vector<uint16_t> limit_;
};

}  // namespace aidl::android::hardware::camera::mainline
