/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <cstdint>
#include <vector>

#include "convert/Image.h"
#include "isp/ThreadPool.h"

namespace aidl::android::hardware::camera::mainline {

// An image plane of signed 16 bit samples, with a margin on the left and right
// that repeats the outermost samples once FillMargin() was called.
class Plane16 {
  public:
    static constexpr int kMargin = 16;

    void Resize(int width, int height);
    void Free() { data_ = {}; }
    int width() const { return width_; }
    int height() const { return height_; }
    int16_t* Row(int y) { return data_.data() + static_cast<size_t>(y) * stride_ + kMargin; }
    const int16_t* Row(int y) const {
        return data_.data() + static_cast<size_t>(y) * stride_ + kMargin;
    }
    // The nearest row of the plane.
    const int16_t* Nearest(int y) const { return Row(y < 0 ? 0 : y >= height_ ? height_ - 1 : y); }
    void FillMargin(int y);

  private:
    int width_ = 0;
    int height_ = 0;
    int stride_ = 0;
    UninitializedVector<int16_t> data_;
};

// Edge preserving noise reduction of a YCbCr 4:2:0 image at several scales:
// fine noise at full size, and what is left of it, coarser and coarser, at
// half the size of the scale before. Averages neighbours that differ less than
// noise does.
class StillDenoise {
  public:
    explicit StillDenoise(ThreadPool* pool) : pool_(pool) {}

    struct Strength {
        // Neighbours count up to this many standard deviations.
        float luma = 3.5f;
        float chroma = 6.0f;
        // Share of the noise that is removed (0-1).
        float luma_share = 0.9f;
        // How coarse the noise is: 0 when that of the samples is independent, 1
        // when it fades with the scale like that of a remosaiced quad Bayer frame.
        float grain = 0.0f;
    };

    // `luma` has the size of the image, `cb`, `cr` and `sigma` half of it.
    // `sigma` is the standard deviation of the luma noise, in units of `luma`.
    void Run(const Strength& strength, Plane16* luma, Plane16* cb, Plane16* cr, Plane16* sigma);

  private:
    static constexpr int kLumaScales = 3;
    static constexpr int kChromaScales = 4;

    void Halve(const Plane16& in, Plane16* out);
    void FillMargins(Plane16* plane);
    // out = fine + (coarse - before) of the scale below, interpolated.
    void AddCoarse(const Plane16& coarse, const Plane16& before, Plane16* fine);
    void FilterLuma(const Plane16& in, const Plane16& sigma, int sigma_shift, float strength,
                    float share, bool wide, Plane16* out);
    void FilterChroma(const Plane16& luma, const Plane16& cb, const Plane16& cr,
                      const Plane16& sigma, float strength, float luma_strength, bool wide,
                      Plane16* out_cb, Plane16* out_cr);

    ThreadPool* const pool_;
    // From half the size on.
    Plane16 luma_[kChromaScales];
    Plane16 filtered_luma_[kChromaScales];
    Plane16 cb_[kChromaScales];
    Plane16 cr_[kChromaScales];
    Plane16 filtered_cb_[kChromaScales];
    Plane16 filtered_cr_[kChromaScales];
    Plane16 sigma_[kChromaScales];
    Plane16 scratch_;
};

}  // namespace aidl::android::hardware::camera::mainline
