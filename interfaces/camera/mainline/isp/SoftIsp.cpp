/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "MainlineCamera_Isp"

#include "isp/SoftIsp.h"

#include "isp/Autofocus.h"
#include "isp/ToneMap.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#if defined(__aarch64__)
#include <arm_neon.h>
#endif

#include <android-base/logging.h>

namespace aidl::android::hardware::camera::mainline {

namespace {

// Statistics come from every kStatsStep-th 2x2 block in both directions.
constexpr uint32_t kStatsStep = 4;
// Without an image to make, only every kAnalyzeStep-th row of blocks is read.
constexpr uint32_t kAnalyzeStep = 4 * kStatsStep;
// Samples at or above this fraction of the white level count as clipped.
constexpr double kClipped = 0.95;

constexpr int kLinearBits = 14;
constexpr int kLinearMax = (1 << kLinearBits) - 1;
constexpr int kShadingOne = 1 << 12;
constexpr int kCcmShift = 12;
// Points of a sampled tone curve.
constexpr int kCurvePoints = 64;
// Largest Q10 row gain for which (sample x gain) fits into 32 bits.
constexpr uint32_t kMaxRowGain = 0xffffffffu / 1023;
// Rows of the output per task.
constexpr int kBandRows = 64;
// Samples of context the demosaicing needs on every side.
constexpr int kMargin = 2;
// Extra output rows computed above and below a band for sharpening.
constexpr int kLumaMargin = 2;
// Rows that share lens shading gains: a small part of a shading grid cell.
constexpr int kGainRows = 8;

double SrgbGamma(double linear) {
    return linear <= 0.0031308 ? 12.92 * linear : 1.055 * std::pow(linear, 1.0 / 2.4) - 0.055;
}

int BlockStart(int i, SoftIsp::Scale scale, int size) {
    const int start = static_cast<int>(((2 * i + 1) * scale.denominator + scale.numerator) /
                                       (2 * scale.numerator)) -
                      1;
    return std::clamp(start, 0, size - 2);
}

int Reflect(int i, int n) {
    return i < 0 ? -i : i >= n ? 2 * n - 2 - i : i;
}

inline int ClampLinear(int value) {
    return value < 0 ? 0 : value > kLinearMax ? kLinearMax : value;
}

template <BayerColor kColor>
inline void Interpolate(const uint16_t* p, int s, int* r, int* g, int* b) {
    const int c = p[0];
    const int n = p[-s], so = p[s], e = p[1], w = p[-1];
    const int n2 = p[-2 * s], s2 = p[2 * s], e2 = p[2], w2 = p[-2];
    const int diagonal = p[-s - 1] + p[-s + 1] + p[s - 1] + p[s + 1];
    if constexpr (kColor == BayerColor::kRed || kColor == BayerColor::kBlue) {
        const int axial2 = n2 + s2 + e2 + w2;
        const int green = (8 * c + 4 * (n + so + e + w) - 2 * axial2 + 8) >> 4;
        const int opposite = (12 * c + 4 * diagonal - 3 * axial2 + 8) >> 4;
        *g = ClampLinear(green);
        if constexpr (kColor == BayerColor::kRed) {
            *r = c;
            *b = ClampLinear(opposite);
        } else {
            *b = c;
            *r = ClampLinear(opposite);
        }
    } else {
        const int horizontal =
                (10 * c + 8 * (e + w) - 2 * (e2 + w2) - 2 * diagonal + (n2 + s2) + 8) >> 4;
        const int vertical =
                (10 * c + 8 * (n + so) - 2 * (n2 + s2) - 2 * diagonal + (e2 + w2) + 8) >> 4;
        *g = c;
        if constexpr (kColor == BayerColor::kGreenRed) {
            *r = ClampLinear(horizontal);
            *b = ClampLinear(vertical);
        } else {
            *b = ClampLinear(horizontal);
            *r = ClampLinear(vertical);
        }
    }
}

// Colour correction and tone curve from linear to 8 bit RGB.
struct ColorPipeline {
    const int32_t* m;
    bool identity;
    std::array<const uint8_t*, 3> tone;

    inline void Correct(int* r, int* g, int* b) const {
        if (identity) return;
        const int rr = (m[0] * *r + m[1] * *g + m[2] * *b + (1 << (kCcmShift - 1))) >> kCcmShift;
        const int gg = (m[3] * *r + m[4] * *g + m[5] * *b + (1 << (kCcmShift - 1))) >> kCcmShift;
        const int bb = (m[6] * *r + m[7] * *g + m[8] * *b + (1 << (kCcmShift - 1))) >> kCcmShift;
        *r = ClampLinear(rr);
        *g = ClampLinear(gg);
        *b = ClampLinear(bb);
    }

    // Writes pixel x of a planar row: `width` red, then green, then blue.
    inline void Apply(int r, int g, int b, uint8_t* row, int x, int width) const {
        Correct(&r, &g, &b);
        row[x] = tone[0][r];
        row[width + x] = tone[1][g];
        row[2 * width + x] = tone[2][b];
    }

    // The tone curves for a planar row of corrected colours.
    inline void ApplyTone(const uint16_t* __restrict linear, int width,
                          uint8_t* __restrict row) const {
        for (int channel = 0; channel < 3; ++channel) {
            const uint8_t* __restrict curve = tone[channel];
            for (int i = channel * width; i < (channel + 1) * width; ++i) row[i] = curve[linear[i]];
        }
    }
};

// Demosaics a pair of rows (the top one at an even row of the frame) into
// planar 8 bit RGB.
template <BayerColor k00, BayerColor k10, BayerColor k01, BayerColor k11>
void DemosaicPair(const uint16_t* top, int stride, int width, const ColorPipeline& color,
                  uint8_t* rgb_top, uint8_t* rgb_bottom) {
    const uint16_t* bottom = top + stride;
    for (int x = 0; x < width; x += 2) {
        int r, g, b;
        Interpolate<k00>(top + x, stride, &r, &g, &b);
        color.Apply(r, g, b, rgb_top, x, width);
        Interpolate<k10>(top + x + 1, stride, &r, &g, &b);
        color.Apply(r, g, b, rgb_top, x + 1, width);
        Interpolate<k01>(bottom + x, stride, &r, &g, &b);
        color.Apply(r, g, b, rgb_bottom, x, width);
        Interpolate<k11>(bottom + x + 1, stride, &r, &g, &b);
        color.Apply(r, g, b, rgb_bottom, x + 1, width);
    }
}

using DemosaicPairFn = void (*)(const uint16_t*, int, int, const ColorPipeline&, uint8_t*,
                                uint8_t*);

DemosaicPairFn GetDemosaicPair(const BayerFormat& bayer) {
    using C = BayerColor;
    switch (bayer.pattern[0]) {
        case C::kRed:
            return DemosaicPair<C::kRed, C::kGreenRed, C::kGreenBlue, C::kBlue>;
        case C::kGreenRed:
            return DemosaicPair<C::kGreenRed, C::kRed, C::kBlue, C::kGreenBlue>;
        case C::kGreenBlue:
            return DemosaicPair<C::kGreenBlue, C::kBlue, C::kRed, C::kGreenRed>;
        case C::kBlue:
        default:
            return DemosaicPair<C::kBlue, C::kGreenBlue, C::kGreenRed, C::kRed>;
    }
}

#if defined(__aarch64__)
// DenoiseRow on 16 samples at a time from x = 1; returns the first sample
// left for the scalar code. Needs threshold <= 64.
int DenoiseRowNeon(const uint8_t* above, const uint8_t* row, const uint8_t* below, int width,
                   int threshold, uint8_t* out) {
    const uint8x16_t limit = vdupq_n_u8(static_cast<uint8_t>(threshold));
    const uint16_t center_weight = static_cast<uint16_t>(4 * threshold);
    const uint16x8_t base = vdupq_n_u16(center_weight);
    const float32x4_t half = vdupq_n_f32(0.5f);
    auto divide = [half](uint32x4_t sum, uint32x4_t weights) {
        const float32x4_t q = vaddq_f32(vdivq_f32(vcvtq_f32_u32(sum), vcvtq_f32_u32(weights)), half);
        return vmovn_u32(vcvtq_u32_f32(q));
    };
    int x = 1;
    for (; x + 16 <= width - 1; x += 16) {
        const uint8x16_t a0 = vld1q_u8(above + x - 1), a1 = vld1q_u8(above + x),
                         a2 = vld1q_u8(above + x + 1);
        const uint8x16_t r0 = vld1q_u8(row + x - 1), r1 = vld1q_u8(row + x),
                         r2 = vld1q_u8(row + x + 1);
        const uint8x16_t b0 = vld1q_u8(below + x - 1), b1 = vld1q_u8(below + x),
                         b2 = vld1q_u8(below + x + 1);
        const uint8x16_t lowest = vminq_u8(vminq_u8(vminq_u8(a0, a1), vminq_u8(a2, r0)),
                                           vminq_u8(vminq_u8(r2, b0), vminq_u8(b1, b2)));
        const uint8x16_t highest = vmaxq_u8(vmaxq_u8(vmaxq_u8(a0, a1), vmaxq_u8(a2, r0)),
                                            vmaxq_u8(vmaxq_u8(r2, b0), vmaxq_u8(b1, b2)));
        const uint8x16_t c = vminq_u8(vmaxq_u8(r1, lowest), highest);
        auto weight = [&](uint8x16_t n) { return vqsubq_u8(limit, vabdq_u8(n, c)); };
        const uint8x16_t w0 = weight(a0), w1 = vshlq_n_u8(weight(a1), 1), w2 = weight(a2);
        const uint8x16_t w3 = vshlq_n_u8(weight(r0), 1), w5 = vshlq_n_u8(weight(r2), 1);
        const uint8x16_t w6 = weight(b0), w7 = vshlq_n_u8(weight(b1), 1), w8 = weight(b2);

        const uint16x8_t c_lo = vmull_u8(vget_low_u8(c), vdup_n_u8(1));
        const uint16x8_t c_hi = vmull_high_u8(c, vdupq_n_u8(1));
        uint16x8_t p_lo[5], p_hi[5];
        p_lo[0] = vmulq_n_u16(c_lo, center_weight);
        p_hi[0] = vmulq_n_u16(c_hi, center_weight);
        p_lo[1] = vmlal_u8(vmull_u8(vget_low_u8(w0), vget_low_u8(a0)), vget_low_u8(w1),
                           vget_low_u8(a1));
        p_hi[1] = vmlal_high_u8(vmull_high_u8(w0, a0), w1, a1);
        p_lo[2] = vmlal_u8(vmull_u8(vget_low_u8(w2), vget_low_u8(a2)), vget_low_u8(w3),
                           vget_low_u8(r0));
        p_hi[2] = vmlal_high_u8(vmull_high_u8(w2, a2), w3, r0);
        p_lo[3] = vmlal_u8(vmull_u8(vget_low_u8(w5), vget_low_u8(r2)), vget_low_u8(w6),
                           vget_low_u8(b0));
        p_hi[3] = vmlal_high_u8(vmull_high_u8(w5, r2), w6, b0);
        p_lo[4] = vmlal_u8(vmull_u8(vget_low_u8(w7), vget_low_u8(b1)), vget_low_u8(w8),
                           vget_low_u8(b2));
        p_hi[4] = vmlal_high_u8(vmull_high_u8(w7, b1), w8, b2);
        uint32x4_t s0 = vmovl_u16(vget_low_u16(p_lo[0])), s1 = vmovl_high_u16(p_lo[0]);
        uint32x4_t s2 = vmovl_u16(vget_low_u16(p_hi[0])), s3 = vmovl_high_u16(p_hi[0]);
        for (int i = 1; i < 5; ++i) {
            s0 = vaddw_u16(s0, vget_low_u16(p_lo[i]));
            s1 = vaddw_high_u16(s1, p_lo[i]);
            s2 = vaddw_u16(s2, vget_low_u16(p_hi[i]));
            s3 = vaddw_high_u16(s3, p_hi[i]);
        }

        uint16x8_t n_lo = vaddw_u8(base, vget_low_u8(w0));
        uint16x8_t n_hi = vaddw_high_u8(base, w0);
        for (const uint8x16_t w : {w1, w2, w3, w5, w6, w7, w8}) {
            n_lo = vaddw_u8(n_lo, vget_low_u8(w));
            n_hi = vaddw_high_u8(n_hi, w);
        }
        const uint16x8_t q_lo = vcombine_u16(divide(s0, vmovl_u16(vget_low_u16(n_lo))),
                                             divide(s1, vmovl_high_u16(n_lo)));
        const uint16x8_t q_hi = vcombine_u16(divide(s2, vmovl_u16(vget_low_u16(n_hi))),
                                             divide(s3, vmovl_high_u16(n_hi)));
        vst1q_u8(out + x, vcombine_u8(vmovn_u16(q_lo), vmovn_u16(q_hi)));
    }
    return x;
}
#endif

// One row of the edge preserving luma denoise: each sample clamped to the
// range of its 8 neighbours, then averaged with those within `threshold`
// levels of it, weighted by closeness (3x3 binomial in space).
void DenoiseRow(const uint8_t* above, const uint8_t* row, const uint8_t* below, int width,
                int threshold, uint8_t* out) {
    auto filter = [threshold](int a0, int a1, int a2, int r0, int r1, int r2, int b0, int b1,
                              int b2) {
        const int lowest = std::min(std::min(std::min(a0, a1), std::min(a2, r0)),
                                    std::min(std::min(r2, b0), std::min(b1, b2)));
        const int highest = std::max(std::max(std::max(a0, a1), std::max(a2, r0)),
                                     std::max(std::max(r2, b0), std::max(b1, b2)));
        const int center = std::min(std::max(r1, lowest), highest);
        auto weight = [&](int n) {
            const int difference = n - center;
            return std::max(threshold - (difference < 0 ? -difference : difference), 0);
        };
        const int w0 = weight(a0), w1 = 2 * weight(a1), w2 = weight(a2), w3 = 2 * weight(r0);
        const int w5 = 2 * weight(r2), w6 = weight(b0), w7 = 2 * weight(b1), w8 = weight(b2);
        const int sum = 4 * threshold * center + w0 * a0 + w1 * a1 + w2 * a2 + w3 * r0 +
                        w5 * r2 + w6 * b0 + w7 * b1 + w8 * b2;
        const int weights = 4 * threshold + w0 + w1 + w2 + w3 + w5 + w6 + w7 + w8;
        return static_cast<uint8_t>(static_cast<float>(sum) / static_cast<float>(weights) + 0.5f);
    };
    out[0] = filter(above[0], above[0], above[1], row[0], row[0], row[1], below[0], below[0],
                    below[1]);
    int start = 1;
#if defined(__aarch64__)
    if (threshold <= 64) start = DenoiseRowNeon(above, row, below, width, threshold, out);
#endif
    for (int x = start; x < width - 1; ++x) {
        out[x] = filter(above[x - 1], above[x], above[x + 1], row[x - 1], row[x], row[x + 1],
                        below[x - 1], below[x], below[x + 1]);
    }
    const int x = width - 1;
    out[x] = filter(above[x - 1], above[x], above[x], row[x - 1], row[x], row[x], below[x - 1],
                    below[x], below[x]);
}

void CorrectHotPixelsScalar(int16_t* row, int stride, int x0, int x1, int threshold,
                            bool high_quality) {
    const int16_t* n2 = row - 2 * stride;
    const int16_t* s2 = row + 2 * stride;
    for (int x = x0; x < x1; ++x) {
        const int a0 = n2[x], a1 = s2[x], a2 = row[x - 2], a3 = row[x + 2];
        const int d0 = n2[x - 2], d1 = n2[x + 2], d2 = s2[x - 2], d3 = s2[x + 2];
        const int lo = std::min(std::min(std::min(a0, a1), std::min(a2, a3)),
                                std::min(std::min(d0, d1), std::min(d2, d3)));
        const int hi = std::max(std::max(std::max(a0, a1), std::max(a2, a3)),
                                std::max(std::max(d0, d1), std::max(d2, d3)));
        const int span = hi - lo;
        const int margin = std::max(threshold, span >> 1);
        const int c = row[x];
        if (c > hi + margin) {
            row[x] = static_cast<int16_t>(high_quality && span <= threshold
                                                  ? (a0 + a1 + a2 + a3 + 2) >> 2
                                                  : hi);
        } else if (c < lo - margin) {
            row[x] = static_cast<int16_t>(high_quality && span <= threshold
                                                  ? (a0 + a1 + a2 + a3 + 2) >> 2
                                                  : lo);
        }
    }
}

}  // namespace

int HotPixelThreshold(IspLook::HotPixelMode mode, double gain, const NoiseModel& noise) {
    if (mode == IspLook::HotPixelMode::kOff) return 0;
    const bool hq = mode == IspLook::HotPixelMode::kHighQuality;
    const double base = hq ? 0.03 : 0.06;
    const double sigmas = hq ? 4.0 : 5.0;
    const double g = std::max(gain, 1.0);
    const double sigma = std::sqrt(noise.shot * g * 0.2 + noise.read * g * g);
    return static_cast<int>(std::clamp(std::lround(std::max(base, sigmas * sigma) * kLinearMax),
                                       1L, static_cast<long>(kLinearMax / 2)));
}

void CorrectHotPixelsRow(int16_t* row, int stride, int width, int threshold, bool high_quality) {
    if (threshold <= 0 || width <= 0) return;
    int x = 0;
#if defined(__aarch64__)
    const int16_t* n2 = row - 2 * stride;
    const int16_t* s2 = row + 2 * stride;
    const int16x8_t vthresh = vdupq_n_s16(static_cast<int16_t>(threshold));
    for (; x + 8 <= width; x += 8) {
        const int16x8_t a0 = vld1q_s16(n2 + x);
        const int16x8_t a1 = vld1q_s16(s2 + x);
        const int16x8_t a2 = vld1q_s16(row + x - 2);
        const int16x8_t a3 = vld1q_s16(row + x + 2);
        const int16x8_t d0 = vld1q_s16(n2 + x - 2);
        const int16x8_t d1 = vld1q_s16(n2 + x + 2);
        const int16x8_t d2 = vld1q_s16(s2 + x - 2);
        const int16x8_t d3 = vld1q_s16(s2 + x + 2);
        const int16x8_t lo = vminq_s16(vminq_s16(vminq_s16(a0, a1), vminq_s16(a2, a3)),
                                       vminq_s16(vminq_s16(d0, d1), vminq_s16(d2, d3)));
        const int16x8_t hi = vmaxq_s16(vmaxq_s16(vmaxq_s16(a0, a1), vmaxq_s16(a2, a3)),
                                       vmaxq_s16(vmaxq_s16(d0, d1), vmaxq_s16(d2, d3)));
        const int16x8_t margin = vmaxq_s16(vthresh, vshrq_n_s16(vsubq_s16(hi, lo), 1));
        const int16x8_t c = vld1q_s16(row + x);
        const uint16x8_t outlier =
                vorrq_u16(vcgtq_s16(c, vqaddq_s16(hi, margin)),
                          vcltq_s16(c, vqsubq_s16(lo, margin)));
        if (vmaxvq_u16(outlier) != 0) {
            CorrectHotPixelsScalar(row, stride, x, x + 8, threshold, high_quality);
        }
    }
#endif
    CorrectHotPixelsScalar(row, stride, x, width, threshold, high_quality);
}

void CorrectHotPixelsRow(uint16_t* row, int stride, int width, int threshold, bool high_quality) {
    // 14 bit linear samples (0..16383) fit non-negatively in int16_t.
    CorrectHotPixelsRow(reinterpret_cast<int16_t*>(row), stride, width, threshold, high_quality);
}

double ToneCurve(double linear, double contrast) {
    const double value = SrgbGamma(linear);
    return (1.0 - contrast) * value + contrast * value * value * (3.0 - 2.0 * value);
}

double ToneCurve(double linear, double contrast, const std::vector<float>& curve) {
    if (curve.size() < 4) return ToneCurve(linear, contrast);
    const size_t last = curve.size() / 2 - 1;
    size_t point = 0;
    size_t end = last;
    while (point < end) {
        const size_t middle = (point + end + 1) / 2;
        if (curve[2 * middle] <= linear) {
            point = middle;
        } else {
            end = middle - 1;
        }
    }
    const double in = curve[2 * point];
    const double out = curve[2 * point + 1];
    if (point == last || linear <= in) return out;
    const double width = curve[2 * point + 2] - in;
    return out + (curve[2 * point + 3] - out) * (linear - in) / width;
}

double ToneCurve(double linear, double contrast, const std::vector<float>& curve, double lift) {
    return ToneCurve(curve.empty() ? linear * LiftGain(linear, lift) : linear, contrast, curve);
}

std::vector<float> SampleToneCurve(const std::function<double(double)>& curve) {
    std::vector<float> points;
    for (int i = 0; i < kCurvePoints; ++i) {
        const double position = static_cast<double>(i) / (kCurvePoints - 1);
        const double linear = position * position;
        points.push_back(static_cast<float>(linear));
        points.push_back(static_cast<float>(std::clamp(curve(linear), 0.0, 1.0)));
    }
    return points;
}

LensShading CropShading(const LensShading& lsc, const FieldOfView& field) {
    LensShading cropped = lsc;
    const auto locate = [](int cell, int cells, double start, double size) {
        const double position = (start + size * cell / (cells - 1)) * (cells - 1);
        const int first = std::clamp(static_cast<int>(position), 0, cells - 2);
        return std::pair(first, position - first);
    };
    if (lsc.columns < 2 || lsc.rows < 2) return cropped;
    for (int row = 0; row < lsc.rows; ++row) {
        const auto [top, down] = locate(row, lsc.rows, field.y, field.height);
        for (int column = 0; column < lsc.columns; ++column) {
            const auto [left, right] = locate(column, lsc.columns, field.x, field.width);
            for (int color = 0; color < 4; ++color) {
                const auto* cell = lsc.gains[color].data() +
                                   static_cast<size_t>(top) * lsc.columns + left;
                const double above = cell[0] * (1.0 - right) + cell[1] * right;
                const double below = cell[lsc.columns] * (1.0 - right) +
                                     cell[lsc.columns + 1] * right;
                cropped.gains[color][static_cast<size_t>(row) * lsc.columns + column] =
                        static_cast<float>(above * (1.0 - down) + below * down);
            }
        }
    }
    return cropped;
}

std::array<std::vector<double>, 4> ShadingGains(const LensShading& lsc, double luma_share) {
    const size_t cells = static_cast<size_t>(lsc.columns) * lsc.rows;
    std::array<std::vector<double>, 4> grids;
    for (int color = 0; color < 4; ++color) grids[color].resize(cells);
    for (size_t i = 0; i < cells; ++i) {
        const double green = (lsc.gains[1][i] + lsc.gains[2][i]) / 2.0;
        const double luma = std::pow(green, luma_share);
        for (int color = 0; color < 4; ++color) {
            grids[color][i] = lsc.gains[color][i] / green * luma;
        }
    }
    return grids;
}

struct SoftIsp::Band {
    // Linear rows with kMargin samples of padding on both sides.
    std::vector<uint16_t> linear;
    std::vector<uint16_t> unpacked;
    // Gains of the even and odd rows of a group of kGainRows rows.
    std::vector<uint32_t> gains[2];
    int gains_group[2] = {-1, -1};
    uint64_t gains_generation[2] = {0, 0};
    // Planar 8 bit RGB of the rows being emitted (per row: red, green, blue),
    // then their luma.
    std::vector<uint8_t> rgb;
    std::vector<uint16_t> linear_rgb;
    std::vector<int16_t> chroma;
    std::vector<uint8_t> luma;
    std::vector<uint8_t> smooth;
    double sums[4] = {};
    uint64_t samples = 0;
    uint64_t clipped = 0;
    std::vector<double> zone_sums;
    std::vector<uint32_t> zone_samples;
    std::vector<uint32_t> zone_clipped;

    void ResetStats() {
        std::fill(std::begin(sums), std::end(sums), 0.0);
        samples = 0;
        clipped = 0;
        constexpr size_t kZones = IspStats::kZoneColumns * IspStats::kZoneRows;
        zone_sums.assign(kZones * 4, 0.0);
        zone_samples.assign(kZones, 0);
        zone_clipped.assign(kZones, 0);
    }
};

SoftIsp::SoftIsp(IspTuning tuning)
    : tuning_(std::move(tuning)), full_shading_(tuning_.lens_shading) {}

SoftIsp::SoftIsp(std::optional<int> black_level)
    : SoftIsp([&] {
          IspTuning tuning;
          tuning.black_level = black_level;
          return tuning;
      }()) {}

SoftIsp::~SoftIsp() = default;

void SoftIsp::SetField(const FieldOfView& field) {
    if (field == field_) return;
    field_ = field;
    params_.reset();
    if (full_shading_.has_value()) tuning_.lens_shading = CropShading(*full_shading_, field);
}

void SoftIsp::BuildShading(uint32_t width, bool enabled) {
    for (auto& grid : shading_) grid.clear();
    shading_rows_ = 0;
    if (!enabled || !tuning_.lens_shading.has_value()) return;

    const LensShading& lsc = *tuning_.lens_shading;
    const auto grids = ShadingGains(lsc, tuning_.lens_shading_luma);

    shading_rows_ = lsc.rows;
    for (int color = 0; color < 4; ++color) {
        auto& resampled = shading_[color];
        resampled.resize(static_cast<size_t>(lsc.rows) * width);
        for (int row = 0; row < lsc.rows; ++row) {
            const double* cells_row = grids[color].data() + static_cast<size_t>(row) * lsc.columns;
            for (uint32_t x = 0; x < width; ++x) {
                const double position =
                        width > 1 ? static_cast<double>(x) * (lsc.columns - 1) / (width - 1) : 0.0;
                const int left = std::min(static_cast<int>(position), lsc.columns - 2);
                const double t = position - left;
                const double gain = cells_row[left] * (1.0 - t) + cells_row[left + 1] * t;
                resampled[static_cast<size_t>(row) * width + x] = static_cast<uint16_t>(
                        std::clamp(std::lround(gain * kShadingOne), 1L, 65535L));
            }
        }
    }
}

void SoftIsp::RowGains(int y, int color_even, int color_odd, uint32_t* gains) const {
    const uint32_t width = width_;
    const uint32_t gain_even = gain_[color_even];
    const uint32_t gain_odd = gain_[color_odd];
    if (shading_rows_ == 0) {
        const uint32_t even = static_cast<uint32_t>(std::min<uint64_t>(uint64_t{gain_even} << 2, kMaxRowGain));
        const uint32_t odd = static_cast<uint32_t>(std::min<uint64_t>(uint64_t{gain_odd} << 2, kMaxRowGain));
        for (uint32_t x = 0; x < width; x += 2) {
            gains[x] = even;
            gains[x + 1] = odd;
        }
        return;
    }
    const double position =
            height_ > 1 ? static_cast<double>(y) * (shading_rows_ - 1) / (height_ - 1) : 0.0;
    const int top = std::min(static_cast<int>(position), shading_rows_ - 2);
    const uint32_t t = static_cast<uint32_t>(std::lround((position - top) * 256));
    const uint16_t* even_top = shading_[color_even].data() + static_cast<size_t>(top) * width;
    const uint16_t* odd_top = shading_[color_odd].data() + static_cast<size_t>(top) * width;
    for (uint32_t x = 0; x < width; x += 2) {
        const uint32_t even = (even_top[x] * (256 - t) + even_top[x + width] * t) >> 10;
        const uint32_t odd = (odd_top[x + 1] * (256 - t) + odd_top[x + 1 + width] * t) >> 10;
        gains[x] = static_cast<uint32_t>(
                std::min<uint64_t>((static_cast<uint64_t>(even) * gain_even) >> 8, kMaxRowGain));
        gains[x + 1] = static_cast<uint32_t>(
                std::min<uint64_t>((static_cast<uint64_t>(odd) * gain_odd) >> 8, kMaxRowGain));
    }
}

void SoftIsp::BuildColor(const IspLook& look) {
    const auto& ccm = look.ccm.has_value() ? look.ccm : tuning_.ccm;
    identity_ccm_ = !ccm.has_value();
    if (ccm.has_value()) {
        for (int i = 0; i < 9; ++i) {
            ccm_[i] = static_cast<int32_t>(std::lround((*ccm)[i] * (1 << kCcmShift)));
        }
    }
    const double contrast = std::clamp(
            static_cast<double>(tuning_.contrast) + look.contrast_delta, 0.0, 1.0);
    for (int channel = 0; channel < 3; ++channel) {
        const auto& curve = look.curves[channel];
        const auto same = std::find(look.curves.begin(), look.curves.begin() + channel, curve);
        const auto source = static_cast<size_t>(same - look.curves.begin());
        if (source < static_cast<size_t>(channel)) {
            tones_[channel] = tones_[source];
            continue;
        }
        auto& tone = tone_[channel];
        tone.resize(kLinearMax + 1);
        for (int i = 0; i <= kLinearMax; ++i) {
            const double value =
                    ToneCurve(static_cast<double>(i) / kLinearMax, contrast, curve, curve_lift_);
            tone[i] = static_cast<uint8_t>(std::clamp(std::lround(255.0 * value), 0L, 255L));
        }
        tones_[channel] = tone.data();
    }
    const double saturation = std::clamp<double>(
            tuning_.saturation.value_or(tuning_.ccm.has_value() ? 1.0 : kSaturation) *
                    look.saturation_scale,
            0.0, 4.0);
    for (int i = 0; i < 256; ++i) {
        chroma_[i] = static_cast<uint8_t>(std::clamp(
                static_cast<int>(std::lround(128 + (i - 128) * saturation)), 16, 240));
    }
}

void SoftIsp::Prepare(const BayerFormat& bayer, uint32_t width, uint32_t height,
                      const IspParams& params) {
    if (bits_ != bayer.bits || width_ != width || height_ != height) {
        bits_ = bayer.bits;
        width_ = width;
        height_ = height;
        const int white = (1 << bits_) - 1;
        black_ = std::clamp(tuning_.black_level.value_or(16 << (bits_ - 8)), 0, white - 1);
        clipped_ = static_cast<int>(white * kClipped);
        zone_column_.resize(width);
        for (uint32_t x = 0; x < width; ++x) {
            zone_column_[x] = static_cast<uint8_t>(x * IspStats::kZoneColumns / width);
        }
        params_.reset();
    }
    if (!params_.has_value() || *params_ != params) {
        if (!params_.has_value() || params_->look.shading != params.look.shading) {
            BuildShading(width, params.look.shading);
        }
        const double lift = CurveLift(params.shadow_lift, params.analogue_gain, tuning_.noise);
        if (!params_.has_value() || params_->look != params.look ||
            curve_lift_ != lift) {
            curve_lift_ = lift;
            BuildColor(params.look);
        }
        const double scale = static_cast<double>(kLinearMax) / ((1 << bits_) - 1 - black_);
        const double gains[4] = {params.red_gain * params.look.wb_scale[0], 1.0, 1.0,
                                 params.blue_gain * params.look.wb_scale[1]};
        for (int color = 0; color < 4; ++color) {
            const double total = scale * gains[color] * params.digital_gain;
            gain_[color] = static_cast<uint32_t>(std::lround(total * 256));
            stats_scale_[color] = 1.0 / (gain_[color] / 256.0 / scale);
        }
        params_ = params;
        ++gains_generation_;
    }
}

void SoftIsp::UnpackRow(const BayerFormat& bayer, const uint8_t* data, uint32_t stride, int y,
                        Band* band, uint16_t* dst, bool stats, int roi_x, int roi_width) {
    const uint32_t width = width_;
    band->unpacked.resize(width);
    UnpackBayerRow(bayer, data + static_cast<size_t>(y) * stride, width, band->unpacked.data());
    const int color_even = static_cast<int>(bayer.ColorAt(0, y));
    const int color_odd = static_cast<int>(bayer.ColorAt(1, y));
    const int parity = y & 1;
    const int group = y / kGainRows;
    if (band->gains_group[parity] != group || band->gains_generation[parity] != gains_generation_) {
        band->gains[parity].resize(width);
        const int middle = std::min(group * kGainRows + kGainRows / 2 + parity,
                                    static_cast<int>(height_) - 1);
        RowGains(middle, color_even, color_odd, band->gains[parity].data());
        band->gains_group[parity] = group;
        band->gains_generation[parity] = gains_generation_;
    }

    const int count = roi_width < 0 ? static_cast<int>(width) : roi_width;
    const int max_w = static_cast<int>(width);
    const uint16_t* raw = band->unpacked.data();
    const uint32_t* gains = band->gains[parity].data();
    const int black = black_;
    auto convert = [&](int sx) {
        const int sample = raw[sx] - black;
        const uint32_t value = (static_cast<uint32_t>(sample < 0 ? 0 : sample) * gains[sx]) >> 10;
        return static_cast<uint16_t>(value > kLinearMax ? kLinearMax : value);
    };
    for (int x = 0; x < count; ++x) {
        dst[x] = convert(roi_x + x);
    }
    dst[-1] = convert(Reflect(roi_x - 1, max_w));
    dst[-2] = convert(Reflect(roi_x - 2, max_w));
    dst[count] = convert(Reflect(roi_x + count, max_w));
    dst[count + 1] = convert(Reflect(roi_x + count + 1, max_w));

    if (stats) AccumulateRowStats(bayer, y, band);
}

void SoftIsp::AccumulateRowStats(const BayerFormat& bayer, int y, Band* band) {
    const uint32_t width = width_;
    const int color_even = static_cast<int>(bayer.ColorAt(0, y));
    const int color_odd = static_cast<int>(bayer.ColorAt(1, y));
    const uint16_t* raw = band->unpacked.data();
    const uint32_t* gains = band->gains[y & 1].data();
    const int black = black_;
    auto unclipped = [&](uint32_t x) {
        const int sample = raw[x] - black;
        return static_cast<double>((static_cast<uint64_t>(sample < 0 ? 0 : sample) * gains[x]) >>
                                   10);
    };
    const size_t zone_row = static_cast<size_t>(y) * IspStats::kZoneRows / height_ *
                            IspStats::kZoneColumns;
    double* zone_sums = band->zone_sums.data() + zone_row * 4;
    uint32_t* zone_samples = band->zone_samples.data() + zone_row;
    uint32_t* zone_clipped = band->zone_clipped.data() + zone_row;
    for (uint32_t x = 0; x < width; x += 2 * kStatsStep) {
        const double even = unclipped(x);
        const double odd = unclipped(x + 1);
        const uint32_t clipped = (raw[x] >= clipped_) + (raw[x + 1] >= clipped_);
        band->sums[color_even] += even;
        band->sums[color_odd] += odd;
        band->clipped += clipped;
        band->samples += 2;
        const int zone = zone_column_[x];
        zone_sums[zone * 4 + color_even] += even;
        zone_sums[zone * 4 + color_odd] += odd;
        zone_clipped[zone] += clipped;
        zone_samples[zone] += 2;
    }
}

void SoftIsp::CollectStatsRow(const BayerFormat& bayer, const uint8_t* data, uint32_t stride, int y,
                              Band* band) {
    const uint32_t width = width_;
    band->unpacked.resize(width);
    UnpackBayerRow(bayer, data + static_cast<size_t>(y) * stride, width, band->unpacked.data());
    const int parity = y & 1;
    const int group = y / kGainRows;
    if (band->gains_group[parity] != group || band->gains_generation[parity] != gains_generation_) {
        band->gains[parity].resize(width);
        const int middle = std::min(group * kGainRows + kGainRows / 2 + parity,
                                    static_cast<int>(height_) - 1);
        RowGains(middle, static_cast<int>(bayer.ColorAt(0, y)),
                 static_cast<int>(bayer.ColorAt(1, y)), band->gains[parity].data());
        band->gains_group[parity] = group;
        band->gains_generation[parity] = gains_generation_;
    }
    AccumulateRowStats(bayer, y, band);
}

void SoftIsp::EmitRows(Band* band, int rows, int y_first, int y0, int y1, int width,
                       I420Image* out) {
    const uint8_t* rgb = band->rgb.data();
    band->luma.resize(static_cast<size_t>(rows) * width);
    uint8_t* luma = band->luma.data();
    for (int i = 0; i < rows; ++i) {
        const uint8_t* __restrict red = rgb + static_cast<size_t>(i) * width * 3;
        const uint8_t* __restrict green = red + width;
        const uint8_t* __restrict blue = green + width;
        uint8_t* __restrict dst = luma + static_cast<size_t>(i) * width;
        for (int x = 0; x < width; ++x) {
            dst[x] = static_cast<uint8_t>(
                    ((66 * red[x] + 129 * green[x] + 25 * blue[x] + 128) >> 8) + 16);
        }
    }

    const uint8_t* chroma = chroma_.data();
    const int pairs = width / 2;
    const int chroma_width = (width + 1) / 2;
    band->chroma.resize(static_cast<size_t>(chroma_width) * 2);
    int16_t* __restrict cbs = band->chroma.data();
    int16_t* __restrict crs = cbs + chroma_width;
    for (int y = y0; y < y1; y += 2) {
        const int i = y - y_first;
        const uint8_t* top = rgb + static_cast<size_t>(i) * width * 3;
        const uint8_t* bottom = i + 1 < rows && y + 1 < out->height() ? top + width * 3 : top;
        const uint8_t* __restrict tr = top;
        const uint8_t* __restrict tg = top + width;
        const uint8_t* __restrict tb = top + 2 * width;
        const uint8_t* __restrict br = bottom;
        const uint8_t* __restrict bg = bottom + width;
        const uint8_t* __restrict bb = bottom + 2 * width;
        for (int c = 0; c < pairs; ++c) {
            const int x = 2 * c;
            const int r = (tr[x] + tr[x + 1] + br[x] + br[x + 1] + 2) >> 2;
            const int g = (tg[x] + tg[x + 1] + bg[x] + bg[x + 1] + 2) >> 2;
            const int b = (tb[x] + tb[x + 1] + bb[x] + bb[x + 1] + 2) >> 2;
            cbs[c] = static_cast<int16_t>(((-38 * r - 74 * g + 112 * b + 128) >> 8) + 128);
            crs[c] = static_cast<int16_t>(((112 * r - 94 * g - 18 * b + 128) >> 8) + 128);
        }
        if (pairs < chroma_width) {
            const int x = width - 1;
            const int r = (2 * tr[x] + 2 * br[x] + 2) >> 2;
            const int g = (2 * tg[x] + 2 * bg[x] + 2) >> 2;
            const int b = (2 * tb[x] + 2 * bb[x] + 2) >> 2;
            cbs[pairs] = static_cast<int16_t>(((-38 * r - 74 * g + 112 * b + 128) >> 8) + 128);
            crs[pairs] = static_cast<int16_t>(((112 * r - 94 * g - 18 * b + 128) >> 8) + 128);
        }
        uint8_t* __restrict u = out->u() + static_cast<size_t>(y / 2) * out->uv_stride();
        uint8_t* __restrict v = out->v() + static_cast<size_t>(y / 2) * out->uv_stride();
        for (int c = 0; c < chroma_width; ++c) {
            u[c] = chroma[std::clamp<int>(cbs[c], 0, 255)];
            v[c] = chroma[std::clamp<int>(crs[c], 0, 255)];
        }
    }

    const int height = out->height();
    const uint8_t* source = luma;
    if (denoise_ > 0 && width >= 3) {
        band->smooth.resize(static_cast<size_t>(rows) * width);
        const int first = std::max(y0 - 1, y_first);
        const int last = std::min(y1 + 1, y_first + rows);
        for (int y = first; y < last; ++y) {
            const int i = y - y_first;
            const uint8_t* row = luma + static_cast<size_t>(i) * width;
            const uint8_t* above = y > 0 && i > 0 ? row - width : row;
            const uint8_t* below = y + 1 < height && i + 1 < rows ? row + width : row;
            DenoiseRow(above, row, below, width, denoise_,
                       band->smooth.data() + static_cast<size_t>(i) * width);
        }
        source = band->smooth.data();
    }

    const int scale =
            params_->look.sharpen ? static_cast<int>(std::lround(tuning_.sharpen * 256)) : 0;
    const int threshold = std::max(tuning_.sharpen_threshold, denoise_ / 6);
    for (int y = y0; y < y1; ++y) {
        const int i = y - y_first;
        const uint8_t* row = source + static_cast<size_t>(i) * width;
        uint8_t* dst = out->y() + static_cast<size_t>(y) * out->y_stride();
        if (scale <= 0 || width < 3) {
            std::memcpy(dst, row, width);
            continue;
        }
        const uint8_t* above = y > 0 ? row - width : row;
        const uint8_t* below = y + 1 < height && i + 1 < rows ? row + width : row;
        dst[0] = row[0];
        dst[width - 1] = row[width - 1];
        for (int x = 1; x < width - 1; ++x) {
            const int blur = (above[x - 1] + 2 * above[x] + above[x + 1] + 2 * row[x - 1] +
                              4 * row[x] + 2 * row[x + 1] + below[x - 1] + 2 * below[x] +
                              below[x + 1] + 8) >> 4;
            const int detail = row[x] - blur;
            const int magnitude = std::max((detail < 0 ? -detail : detail) - threshold, 0);
            const int cored = detail < 0 ? -magnitude : magnitude;
            const int value = row[x] + ((cored * scale + 128) >> 8);
            dst[x] = static_cast<uint8_t>(value < 16 ? 16 : value > 235 ? 235 : value);
        }
    }
}

void SoftIsp::ProcessBand(const BayerFormat& bayer, const uint8_t* data, uint32_t stride,
                          const Rect& roi, int y0, int y1, I420Image* out, Band* band) {
    const int height = static_cast<int>(height_);
    const int out_width = roi.width;
    const int out_height = roi.height;
    const int padded = out_width + 2 * kMargin;
    const int p0 = std::max(y0 - kLumaMargin, 0);
    const int p1 = std::min(y1 + kLumaMargin, out_height);
    const int rows = p1 - p0 + 2 * kMargin;
    band->linear.resize(static_cast<size_t>(rows) * padded);
    for (int i = 0; i < rows; ++i) {
        const int out_pos = p0 - kMargin + i;
        const int y = Reflect(roi.y + out_pos, height);
        const bool stats = out_pos >= y0 && out_pos < y1 && ((y / 2) % kStatsStep == 0);
        UnpackRow(bayer, data, stride, y, band,
                  band->linear.data() + static_cast<size_t>(i) * padded + kMargin, stats, roi.x,
                  out_width);
    }

    const ColorPipeline color{ccm_.data(), identity_ccm_, tones_};
    const DemosaicPairFn demosaic = GetDemosaicPair(bayer);
    const int out_rows = p1 - p0;
    if (hot_pixel_threshold_ > 0) {
        for (int oy = p0; oy < p1; ++oy) {
            CorrectHotPixelsRow(band->linear.data() +
                                        static_cast<size_t>(oy - p0 + kMargin) * padded + kMargin,
                                padded, out_width, hot_pixel_threshold_, hot_pixel_hq_);
        }
    }
    band->rgb.resize(static_cast<size_t>(out_rows) * out_width * 3);
    for (int oy = p0; oy < p1; oy += 2) {
        const uint16_t* top = band->linear.data() +
                              static_cast<size_t>(oy - p0 + kMargin) * padded + kMargin;
        uint8_t* rgb = band->rgb.data() + static_cast<size_t>(oy - p0) * out_width * 3;
        demosaic(top, padded, out_width, color, rgb, rgb + out_width * 3);
    }
    EmitRows(band, out_rows, p0, y0, y1, out_width, out);
}

void SoftIsp::ProcessBandHalf(const BayerFormat& bayer, const uint8_t* data, uint32_t stride,
                              int y0, int y1, I420Image* out, Band* band) {
    const int width = static_cast<int>(width_);
    const int height = static_cast<int>(height_);
    const int padded = width + 2 * kMargin;
    const int out_width = out->width();
    const int out_height = out->height();
    const int p0 = std::max(y0 - kLumaMargin, 0);
    const int p1 = std::min(y1 + kLumaMargin, out_height);
    const int out_rows = p1 - p0;
    const bool hot_pixel = hot_pixel_threshold_ > 0;
    const int ring = hot_pixel ? 6 : 2;
    band->linear.resize(static_cast<size_t>(ring) * padded);
    band->rgb.resize(static_cast<size_t>(out_rows) * out_width * 3);
    band->linear_rgb.resize(static_cast<size_t>(out_width) * 3);

    int position[4];
    for (int i = 0; i < 4; ++i) position[static_cast<int>(bayer.pattern[i])] = i;
    const ColorPipeline color{ccm_.data(), identity_ccm_, tones_};

    if (!hot_pixel) {
        for (int oy = p0; oy < p1; ++oy) {
            const bool core = oy >= y0 && oy < y1;
            for (int i = 0; i < 2; ++i) {
                const int y = 2 * oy + i;
                UnpackRow(bayer, data, stride, y, band,
                          band->linear.data() + static_cast<size_t>(i) * padded + kMargin,
                          core && (oy % kStatsStep == 0));
            }
            const uint16_t* row0 = band->linear.data() + kMargin;
            const uint16_t* row1 = row0 + padded;
            const uint16_t* samples[4] = {row0, row0 + 1, row1, row1 + 1};
            const uint16_t* red = samples[position[static_cast<int>(BayerColor::kRed)]];
            const uint16_t* green_red = samples[position[static_cast<int>(BayerColor::kGreenRed)]];
            const uint16_t* green_blue = samples[position[static_cast<int>(BayerColor::kGreenBlue)]];
            const uint16_t* blue = samples[position[static_cast<int>(BayerColor::kBlue)]];
            uint8_t* __restrict rgb = band->rgb.data() + static_cast<size_t>(oy - p0) * out_width * 3;
            uint16_t* __restrict lr = band->linear_rgb.data();
            uint16_t* __restrict lg = lr + out_width;
            uint16_t* __restrict lb = lg + out_width;
            for (int ox = 0; ox < out_width; ++ox) {
                const int x = 2 * ox;
                int r = red[x];
                int g = (green_red[x] + green_blue[x] + 1) >> 1;
                int b = blue[x];
                color.Correct(&r, &g, &b);
                lr[ox] = static_cast<uint16_t>(r);
                lg[ox] = static_cast<uint16_t>(g);
                lb[ox] = static_cast<uint16_t>(b);
            }
            color.ApplyTone(lr, out_width, rgb);
        }
    } else {
        int held[6] = {-100, -100, -100, -100, -100, -100};
        const auto load = [&](int y_raw) {
            const int y = Reflect(y_raw, height);
            const int slot = ((y_raw % 6) + 6) % 6;
            if (held[slot] == y_raw) return;
            held[slot] = y_raw;
            const bool stats = y_raw >= 2 * y0 && y_raw < 2 * y1 &&
                               ((y_raw / 2) % kStatsStep == 0);
            UnpackRow(bayer, data, stride, y, band,
                      band->linear.data() + static_cast<size_t>(slot) * padded + kMargin, stats);
        };
        std::vector<uint16_t> temp(static_cast<size_t>(6) * padded);
        for (int oy = p0; oy < p1; ++oy) {
            const int base_y = 2 * oy;
            for (int d = -2; d <= 3; ++d) load(base_y + d);
            for (int d = -2; d <= 3; ++d) {
                const int slot = (((base_y + d) % 6) + 6) % 6;
                std::memcpy(temp.data() + static_cast<size_t>(d + 2) * padded,
                            band->linear.data() + static_cast<size_t>(slot) * padded,
                            static_cast<size_t>(padded) * sizeof(uint16_t));
            }
            uint16_t* row0 = temp.data() + 2 * padded + kMargin;
            uint16_t* row1 = row0 + padded;
            CorrectHotPixelsRow(row0, padded, width, hot_pixel_threshold_, hot_pixel_hq_);
            CorrectHotPixelsRow(row1, padded, width, hot_pixel_threshold_, hot_pixel_hq_);
            const uint16_t* samples[4] = {row0, row0 + 1, row1, row1 + 1};
            const uint16_t* red = samples[position[static_cast<int>(BayerColor::kRed)]];
            const uint16_t* green_red = samples[position[static_cast<int>(BayerColor::kGreenRed)]];
            const uint16_t* green_blue = samples[position[static_cast<int>(BayerColor::kGreenBlue)]];
            const uint16_t* blue = samples[position[static_cast<int>(BayerColor::kBlue)]];
            uint8_t* __restrict rgb = band->rgb.data() + static_cast<size_t>(oy - p0) * out_width * 3;
            uint16_t* __restrict lr = band->linear_rgb.data();
            uint16_t* __restrict lg = lr + out_width;
            uint16_t* __restrict lb = lg + out_width;
            for (int ox = 0; ox < out_width; ++ox) {
                const int x = 2 * ox;
                int r = red[x];
                int g = (green_red[x] + green_blue[x] + 1) >> 1;
                int b = blue[x];
                color.Correct(&r, &g, &b);
                lr[ox] = static_cast<uint16_t>(r);
                lg[ox] = static_cast<uint16_t>(g);
                lb[ox] = static_cast<uint16_t>(b);
            }
            color.ApplyTone(lr, out_width, rgb);
        }
    }
    EmitRows(band, out_rows, p0, y0, y1, out_width, out);
}

void SoftIsp::ProcessBandScaled(const BayerFormat& bayer, const uint8_t* data, uint32_t stride,
                                int y0, int y1, I420Image* out, Band* band) {
    const int width = static_cast<int>(width_);
    const int height = static_cast<int>(height_);
    const int padded = width + 2 * kMargin;
    const int out_width = out->width();
    const int out_height = out->height();
    const int p0 = std::max(y0 - kLumaMargin, 0);
    const int p1 = std::min(y1 + kLumaMargin, out_height);
    const int out_rows = p1 - p0;
    band->linear.resize(static_cast<size_t>(2) * padded);
    band->rgb.resize(static_cast<size_t>(out_rows) * out_width * 3);
    band->linear_rgb.resize(static_cast<size_t>(out_width) * 3);

    int parity[4];
    for (int i = 0; i < 4; ++i) parity[static_cast<int>(bayer.pattern[i])] = i / 2;
    const uint16_t* rows[2] = {band->linear.data() + kMargin,
                               band->linear.data() + padded + kMargin};
    const uint16_t* red = rows[parity[static_cast<int>(BayerColor::kRed)]];
    const uint16_t* green_red = rows[parity[static_cast<int>(BayerColor::kGreenRed)]];
    const uint16_t* green_blue = rows[parity[static_cast<int>(BayerColor::kGreenBlue)]];
    const uint16_t* blue = rows[parity[static_cast<int>(BayerColor::kBlue)]];
    const int32_t* __restrict red_x = block_columns_[static_cast<int>(BayerColor::kRed)].data();
    const int32_t* __restrict green_red_x =
            block_columns_[static_cast<int>(BayerColor::kGreenRed)].data();
    const int32_t* __restrict green_blue_x =
            block_columns_[static_cast<int>(BayerColor::kGreenBlue)].data();
    const int32_t* __restrict blue_x = block_columns_[static_cast<int>(BayerColor::kBlue)].data();
    const ColorPipeline color{ccm_.data(), identity_ccm_, tones_};

    const int stats0 = BlockStart(y0, scale_, height);
    const int stats1 = y1 < out_height ? BlockStart(y1, scale_, height) : height;
    int held[2] = {-1, -1};
    for (int oy = p0; oy < p1; ++oy) {
        const int block = BlockStart(oy, scale_, height);
        for (int y = block; y < block + 2; ++y) {
            if (held[y & 1] == y) continue;
            held[y & 1] = y;
            UnpackRow(bayer, data, stride, y, band,
                      band->linear.data() + static_cast<size_t>(y & 1) * padded + kMargin,
                      y >= stats0 && y < stats1 && (y / 2) % kStatsStep == 0);
        }
        uint8_t* __restrict rgb = band->rgb.data() + static_cast<size_t>(oy - p0) * out_width * 3;
        uint16_t* __restrict lr = band->linear_rgb.data();
        uint16_t* __restrict lg = lr + out_width;
        uint16_t* __restrict lb = lg + out_width;
        for (int ox = 0; ox < out_width; ++ox) {
            int r = red[red_x[ox]];
            int g = (green_red[green_red_x[ox]] + green_blue[green_blue_x[ox]] + 1) >> 1;
            int b = blue[blue_x[ox]];
            color.Correct(&r, &g, &b);
            lr[ox] = static_cast<uint16_t>(r);
            lg[ox] = static_cast<uint16_t>(g);
            lb[ox] = static_cast<uint16_t>(b);
        }
        color.ApplyTone(lr, out_width, rgb);
    }
    EmitRows(band, out_rows, p0, y0, y1, out_width, out);
}

void SoftIsp::DenoiseChroma(I420Image* out) {
    const int radius = tuning_.chroma_denoise;
    if (radius <= 0) return;
    const int width = (out->width() + 1) / 2;
    const int height = (out->height() + 1) / 2;
    if (width <= radius + 1 || height <= radius + 1) return;
    const int stride = out->uv_stride();
    const size_t plane = static_cast<size_t>(stride) * height;
    scratch_.resize(2 * plane);
    uint8_t* planes[2] = {out->u(), out->v()};
    const int window = 2 * radius + 1;
    const int reciprocal = (1 << 16) / window;

    const int tasks = (height + kBandRows - 1) / kBandRows;
    auto average = [reciprocal](uint32_t sum) {
        return static_cast<uint8_t>((sum * static_cast<uint32_t>(reciprocal) + (1u << 15)) >> 16);
    };
    uint8_t* const temp = scratch_.data();
    pool_->Run(2 * tasks, [=](int task) {
        const int p = task % 2;
        const int y0 = (task / 2) * kBandRows;
        const int y1 = std::min(y0 + kBandRows, height);
        std::vector<uint16_t> storage(width);
        uint16_t* __restrict sums = storage.data();
        for (int y = y0; y < y1; ++y) {
            const uint8_t* __restrict src = planes[p] + static_cast<size_t>(y) * stride;
            uint8_t* __restrict dst = temp + p * plane + static_cast<size_t>(y) * stride;
            std::fill(sums, sums + width, 0);
            for (int i = -radius; i <= radius; ++i) {
                for (int x = radius; x < width - radius; ++x) sums[x] += src[x + i];
            }
            for (int x = 0; x < width; ++x) {
                if (x == radius) x = std::max(width - radius, radius);
                for (int i = -radius; i <= radius; ++i) sums[x] += src[Reflect(x + i, width)];
            }
            for (int x = 0; x < width; ++x) dst[x] = average(sums[x]);
        }
    });
    pool_->Run(2 * tasks, [=](int task) {
        const int p = task % 2;
        const int y0 = (task / 2) * kBandRows;
        const int y1 = std::min(y0 + kBandRows, height);
        const uint8_t* src = temp + p * plane;
        std::vector<uint16_t> storage(width);
        uint16_t* __restrict sums = storage.data();
        for (int y = y0; y < y1; ++y) {
            std::fill(sums, sums + width, 0);
            for (int i = -radius; i <= radius; ++i) {
                const uint8_t* __restrict row =
                        src + static_cast<size_t>(Reflect(y + i, height)) * stride;
                for (int x = 0; x < width; ++x) sums[x] += row[x];
            }
            uint8_t* __restrict dst = planes[p] + static_cast<size_t>(y) * stride;
            for (int x = 0; x < width; ++x) dst[x] = average(sums[x]);
        }
    });
}

std::optional<SoftIsp::Layout> SoftIsp::GetLayout(const CaptureFormat& format,
                                                  const CapturedFrame& frame) {
    const auto bayer = GetBayerFormat(format.fourcc);
    if (!bayer.has_value() || frame.error || frame.planes.size() != 1 ||
        format.planes.size() != 1) {
        return std::nullopt;
    }
    // Whole 2x2 blocks only; the demosaicing needs a few of them.
    const uint32_t width = format.width & ~1u;
    const uint32_t height = format.height & ~1u;
    if (width < 4 || height < 4) return std::nullopt;
    const uint32_t row_bytes = bayer->RowBytes(width);
    const uint32_t stride = std::max(format.planes[0].bytes_per_line, row_bytes);
    const size_t needed = static_cast<size_t>(stride) * (height - 1) + row_bytes;
    if (frame.planes[0].bytes_used < needed) {
        LOG(DEBUG) << "dropping short raw frame " << frame.sequence << " ("
                   << frame.planes[0].bytes_used << " of " << needed << " bytes)";
        return std::nullopt;
    }
    return Layout{*bayer, width, height, stride};
}

std::optional<double> SoftIsp::FocusMeasure(const CaptureFormat& format,
                                            const CapturedFrame& frame, const IspParams& params,
                                            const Rect& window) {
    if (scale_.numerator >= scale_.denominator) return std::nullopt;
    const auto layout = GetLayout(format, frame);
    if (!layout.has_value()) return std::nullopt;
    Prepare(layout->bayer, layout->width, layout->height, params);
    const auto to_half = [this](int32_t value) {
        return static_cast<int32_t>(static_cast<int64_t>(value) * scale_.denominator /
                                    (2 * scale_.numerator));
    };
    const Rect half_window = {to_half(window.x), to_half(window.y), to_half(window.width),
                              to_half(window.height)};

    const int32_t out_width = static_cast<int32_t>(layout->width / 2);
    const int32_t out_height = static_cast<int32_t>(layout->height / 2);
    const int32_t scale = FocusMeasureScale(out_width);
    const int32_t x0 = std::clamp(half_window.x, 0, out_width);
    const int32_t y0 = std::clamp(half_window.y, 0, out_height);
    const int32_t columns =
            (std::clamp(half_window.x + half_window.width, x0, out_width) - x0) / scale;
    const int32_t rows =
            (std::clamp(half_window.y + half_window.height, y0, out_height) - y0) / scale;
    if (columns < 2 || rows < 2) return 0.0;

    // Luma of a grey of the white balanced 2x2 block's mean: the tone
    // curve, then BT.601.
    std::array<uint8_t, kLinearMax + 1> luma;
    for (int i = 0; i <= kLinearMax; ++i) {
        luma[i] = static_cast<uint8_t>(((220 * tones_[1][i] + 128) >> 8) + 16);
    }
    const BayerFormat& bayer = layout->bayer;
    const uint32_t gains[4] = {gain_[static_cast<int>(bayer.ColorAt(0, 0))],
                               gain_[static_cast<int>(bayer.ColorAt(1, 0))],
                               gain_[static_cast<int>(bayer.ColorAt(0, 1))],
                               gain_[static_cast<int>(bayer.ColorAt(1, 1))]};
    const int black = black_;
    auto linear = [black](int sample, uint32_t gain) {
        const int value = sample - black;
        return (static_cast<uint32_t>(value < 0 ? 0 : value) * gain) >> 8;
    };

    const uint32_t samples = static_cast<uint32_t>(2 * (x0 + columns * scale));
    std::vector<uint16_t> top(samples), bottom(samples);
    std::vector<int32_t> blocks(static_cast<size_t>(columns) * rows, 0);
    const uint8_t* data = frame.planes[0].data;
    for (int32_t row = 0; row < rows; ++row) {
        int32_t* out = blocks.data() + static_cast<size_t>(row) * columns;
        for (int32_t dy = 0; dy < scale; ++dy) {
            const size_t y = 2 * static_cast<size_t>(y0 + row * scale + dy);
            UnpackBayerRow(bayer, data + y * layout->stride, samples, top.data());
            UnpackBayerRow(bayer, data + (y + 1) * layout->stride, samples, bottom.data());
            for (int32_t column = 0; column < columns; ++column) {
                int32_t sum = 0;
                for (int32_t dx = 0; dx < scale; ++dx) {
                    const size_t x = 2 * static_cast<size_t>(x0 + column * scale + dx);
                    const uint32_t value =
                            (linear(top[x], gains[0]) + linear(top[x + 1], gains[1]) +
                             linear(bottom[x], gains[2]) + linear(bottom[x + 1], gains[3]) + 2) >>
                            2;
                    sum += luma[value > kLinearMax ? kLinearMax : value];
                }
                out[column] += sum;
            }
        }
    }
    // Without the ISP's denoise: a floor rising with the gain keeps the
    // measure close to that of the processed image (imx576, 1x to 22x).
    const double gain = std::max(params.analogue_gain * params.digital_gain, 1.0);
    const double noise = std::max(1.0, std::pow(gain / 4.0, 0.35));
    return mainline::FocusMeasure(blocks, columns, rows, scale, noise);
}

void SoftIsp::FinishStats(int bands) {
    constexpr size_t kZones = IspStats::kZoneColumns * IspStats::kZoneRows;
    double sums[4] = {};
    uint64_t samples = 0;
    uint64_t clipped_samples = 0;
    std::vector<double> zone_sums(kZones * 4, 0.0);
    std::vector<uint64_t> zone_samples(kZones, 0);
    std::vector<uint64_t> zone_clipped(kZones, 0);
    for (int task = 0; task < bands; ++task) {
        const Band& band = *bands_[task];
        for (int color = 0; color < 4; ++color) sums[color] += band.sums[color];
        samples += band.samples;
        clipped_samples += band.clipped;
        for (size_t i = 0; i < kZones * 4; ++i) zone_sums[i] += band.zone_sums[i];
        for (size_t i = 0; i < kZones; ++i) {
            zone_samples[i] += band.zone_samples[i];
            zone_clipped[i] += band.zone_clipped[i];
        }
    }
    // A quarter of the samples are red, a quarter blue, half green.
    auto means = [&](const double* color_sums, uint64_t count, uint64_t clipped) {
        IspZone zone;
        if (count == 0) return zone;
        const double quarter = count / 4.0;
        auto mean = [&](BayerColor color) {
            const int index = static_cast<int>(color);
            return color_sums[index] * stats_scale_[index] / quarter / kLinearMax;
        };
        zone.red = mean(BayerColor::kRed);
        zone.blue = mean(BayerColor::kBlue);
        zone.green = (mean(BayerColor::kGreenRed) + mean(BayerColor::kGreenBlue)) / 2;
        zone.saturated = static_cast<double>(clipped) / count;
        return zone;
    };
    if (samples > 0) {
        stats_.valid = true;
        const IspZone whole = means(sums, samples, clipped_samples);
        stats_.red = whole.red;
        stats_.green = whole.green;
        stats_.blue = whole.blue;
        stats_.saturated = whole.saturated;
        stats_.zones.resize(kZones);
        for (size_t i = 0; i < kZones; ++i) {
            stats_.zones[i] = means(&zone_sums[i * 4], zone_samples[i], zone_clipped[i]);
        }
    }
}

namespace {

// Two rows of samples, starting at an even one, to one row of `stats`.
void AddLowBits(const BayerFormat& bayer, const uint16_t* raw, int y, int row, LowBitStats* stats) {
    constexpr int kPairs = LowBitStats::kColumnWidth / 2;
    for (int column = 0; column < stats->columns; ++column) {
        const uint16_t* block = raw + column * LowBitStats::kColumnWidth;
        uint32_t sums[2] = {};
        uint32_t low[2] = {};
        for (int i = 0; i < kPairs; ++i) {
            sums[0] += block[2 * i];
            sums[1] += block[2 * i + 1];
            low[0] += block[2 * i] & 3;
            low[1] += block[2 * i + 1] & 3;
        }
        const size_t cell = static_cast<size_t>(row) * stats->columns + column;
        for (int i = 0; i < 2; ++i) {
            const BayerColor color = bayer.ColorAt(i, y);
            const int channel = color == BayerColor::kRed ? 0 : color == BayerColor::kBlue ? 2 : 1;
            const float share = (channel == 1 ? 0.5f : 1.0f) / kPairs;
            stats->sample[cell][channel] += sums[i] * share;
            stats->low_bits[cell][channel] += low[i] * share;
        }
    }
}

}  // namespace

bool SoftIsp::Analyze(const CaptureFormat& format, const CapturedFrame& frame,
                      const IspParams& params, LowBitStats* low_bits) {
    stats_ = {};
    if (low_bits != nullptr) *low_bits = {};
    const auto layout = GetLayout(format, frame);
    if (!layout.has_value()) return false;

    Pool();
    Prepare(layout->bayer, layout->width, layout->height, params);

    const int groups = static_cast<int>((layout->height / 2 + kAnalyzeStep - 1) / kAnalyzeStep);
    const int tasks = std::min(4, groups);
    while (bands_.size() < static_cast<size_t>(tasks)) bands_.push_back(std::make_unique<Band>());
    if (low_bits != nullptr && layout->bayer.bits == 10) {
        low_bits->columns = static_cast<int>(layout->width) / LowBitStats::kColumnWidth;
        low_bits->rows = groups;
        low_bits->row_height = 2 * kAnalyzeStep;
        low_bits->sample.resize(static_cast<size_t>(low_bits->columns) * groups);
        low_bits->low_bits.resize(low_bits->sample.size());
    } else {
        low_bits = nullptr;
    }
    pool_->Run(tasks, [&](int task) {
        Band* band = bands_[task].get();
        band->ResetStats();
        for (int i = task * groups / tasks; i < (task + 1) * groups / tasks; ++i) {
            const int y = 2 * kAnalyzeStep * i;
            for (const int row : {y, y + 1}) {
                CollectStatsRow(layout->bayer, frame.planes[0].data, layout->stride, row, band);
                if (low_bits != nullptr) {
                    AddLowBits(layout->bayer, band->unpacked.data(), row, i, low_bits);
                }
            }
        }
    });
    FinishStats(tasks);
    return true;
}

bool SoftIsp::Unpack(const CaptureFormat& format, const CapturedFrame& frame, RawImage* out) {
    const auto layout = GetLayout(format, frame);
    if (!layout.has_value()) return false;

    Pool();
    out->size = {static_cast<int32_t>(layout->width), static_cast<int32_t>(layout->height)};
    out->samples.resize(static_cast<size_t>(layout->width) * layout->height);
    constexpr uint32_t kTasks = 4;
    pool_->Run(kTasks, [&](int task) {
        for (uint32_t y = task * layout->height / kTasks; y < (task + 1) * layout->height / kTasks;
             ++y) {
            UnpackBayerRow(layout->bayer,
                           frame.planes[0].data + static_cast<size_t>(y) * layout->stride,
                           layout->width,
                           out->samples.data() + static_cast<size_t>(y) * layout->width);
        }
    });
    return true;
}

bool SoftIsp::Process(const CaptureFormat& format, const CapturedFrame& frame,
                      const IspParams& params, I420Image* out, std::optional<Rect> roi) {
    stats_ = {};
    const auto layout = GetLayout(format, frame);
    if (!layout.has_value()) return false;
    const auto& bayer = layout->bayer;
    const uint32_t width = layout->width;
    const uint32_t height = layout->height;
    const uint32_t stride = layout->stride;

    Pool();
    Prepare(bayer, width, height, params);

    const int32_t max_w = static_cast<int32_t>(width);
    const int32_t max_h = static_cast<int32_t>(height);
    Rect full_roi = {0, 0, max_w, max_h};
    bool roi_active = false;
    if (roi.has_value()) {
        const int32_t x0 = std::clamp(roi->x & ~1, 0, std::max(0, max_w - 4));
        const int32_t y0 = std::clamp(roi->y & ~1, 0, std::max(0, max_h - 4));
        const int32_t x1 = std::clamp((roi->x + roi->width + 1) & ~1, x0 + 4, max_w);
        const int32_t y1 = std::clamp((roi->y + roi->height + 1) & ~1, y0 + 4, max_h);
        const Rect clamped = {x0, y0, x1 - x0, y1 - y0};
        if (clamped != full_roi) {
            full_roi = clamped;
            roi_active = true;
        }
    }

    const Scale scale = scale_;
    const bool blocks = !roi_active && scale.numerator < scale.denominator;
    const double total_gain = std::max(params.analogue_gain * params.digital_gain, 1.0);
    hot_pixel_threshold_ = HotPixelThreshold(params.look.hot_pixel, total_gain, tuning_.noise);
    hot_pixel_hq_ = params.look.hot_pixel == IspLook::HotPixelMode::kHighQuality;
    denoise_ = 0;
    if (tuning_.luma_denoise > 0.0f && params.look.denoise) {
        // Below full resolution every pixel averages 2x2 samples: half the
        // noise.
        denoise_ = static_cast<int>(std::clamp(
                std::lround(tuning_.luma_denoise * std::sqrt(total_gain) * (blocks ? 1 : 2)), 1L,
                64L));
    }
    const int out_width = roi_active ? full_roi.width
                                     : static_cast<int>(blocks ? Scaled(width, scale) : width);
    const int out_height = roi_active ? full_roi.height
                                      : static_cast<int>(blocks ? Scaled(height, scale) : height);
    out->Resize(out_width, out_height);
    out->full_range = false;

    if (blocks && scale != kHalf) {
        for (int i = 0; i < 4; ++i) {
            const int color = static_cast<int>(bayer.pattern[i]);
            const int parity = i % 2;
            auto& columns = block_columns_[color];
            columns.resize(out_width);
            for (int x = 0; x < out_width; ++x) {
                const int start = BlockStart(x, scale, static_cast<int>(width));
                columns[x] = start + ((parity - start) & 1);
            }
        }
    }

    const int tasks = (out_height + kBandRows - 1) / kBandRows;
    while (bands_.size() < static_cast<size_t>(tasks)) bands_.push_back(std::make_unique<Band>());
    const uint8_t* data = frame.planes[0].data;
    pool_->Run(tasks, [&](int task) {
        Band* band = bands_[task].get();
        band->ResetStats();
        const int y0 = task * kBandRows;
        const int y1 = std::min(y0 + kBandRows, out_height);
        if (roi_active) {
            ProcessBand(bayer, data, stride, full_roi, y0, y1, out, band);
        } else if (scale == kHalf) {
            ProcessBandHalf(bayer, data, stride, y0, y1, out, band);
        } else if (blocks) {
            ProcessBandScaled(bayer, data, stride, y0, y1, out, band);
        } else {
            ProcessBand(bayer, data, stride, full_roi, y0, y1, out, band);
        }
    });

    int total_bands = tasks;
    if (roi_active) {
        std::vector<int> extra_rows;
        for (int y = 0; y < full_roi.y; ++y) {
            if ((y / 2) % kStatsStep == 0) extra_rows.push_back(y);
        }
        for (int y = full_roi.y + full_roi.height; y < max_h; ++y) {
            if ((y / 2) % kStatsStep == 0) extra_rows.push_back(y);
        }
        if (!extra_rows.empty()) {
            const int stats_tasks = std::min<int>(8, static_cast<int>(extra_rows.size()));
            total_bands = std::max(tasks, stats_tasks);
            while (bands_.size() < static_cast<size_t>(total_bands)) {
                bands_.push_back(std::make_unique<Band>());
            }
            for (int t = tasks; t < total_bands; ++t) bands_[t]->ResetStats();
            pool_->Run(stats_tasks, [&](int t) {
                Band* band = bands_[t].get();
                const size_t begin = static_cast<size_t>(t) * extra_rows.size() / stats_tasks;
                const size_t end = static_cast<size_t>(t + 1) * extra_rows.size() / stats_tasks;
                for (size_t i = begin; i < end; ++i) {
                    CollectStatsRow(bayer, data, stride, extra_rows[i], band);
                }
            });
        }
    }

    FinishStats(total_bands);
    if (params.look.denoise) DenoiseChroma(out);
    return true;
}

void DemosaicBilinear(const uint8_t* mosaic, int width, int height, const BayerFormat& format,
                      uint8_t* argb) {
    for (int y = 0; y < height; ++y) {
        const uint8_t* up = mosaic + static_cast<size_t>(Reflect(y - 1, height)) * width;
        const uint8_t* mid = mosaic + static_cast<size_t>(y) * width;
        const uint8_t* down = mosaic + static_cast<size_t>(Reflect(y + 1, height)) * width;
        uint8_t* out = argb + static_cast<size_t>(y) * width * 4;
        for (int x = 0; x < width; ++x) {
            const int left = Reflect(x - 1, width);
            const int right = Reflect(x + 1, width);
            const int center = mid[x];
            const int horizontal = (mid[left] + mid[right] + 1) >> 1;
            const int vertical = (up[x] + down[x] + 1) >> 1;
            int r, g, b;
            switch (format.ColorAt(x, y)) {
                case BayerColor::kRed:
                    r = center;
                    g = (mid[left] + mid[right] + up[x] + down[x] + 2) >> 2;
                    b = (up[left] + up[right] + down[left] + down[right] + 2) >> 2;
                    break;
                case BayerColor::kBlue:
                    b = center;
                    g = (mid[left] + mid[right] + up[x] + down[x] + 2) >> 2;
                    r = (up[left] + up[right] + down[left] + down[right] + 2) >> 2;
                    break;
                case BayerColor::kGreenRed:
                    // Red to the left and right, blue above and below.
                    g = center;
                    r = horizontal;
                    b = vertical;
                    break;
                case BayerColor::kGreenBlue:
                default:
                    g = center;
                    b = horizontal;
                    r = vertical;
                    break;
            }
            out[4 * x] = static_cast<uint8_t>(b);
            out[4 * x + 1] = static_cast<uint8_t>(g);
            out[4 * x + 2] = static_cast<uint8_t>(r);
            out[4 * x + 3] = 255;
        }
    }
}

}  // namespace aidl::android::hardware::camera::mainline
