/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#include "isp/StillDenoise.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <utility>

namespace aidl::android::hardware::camera::mainline {

namespace {

// Loops only get vectorized when their bounds are local to the task: what a
// lambda captures by reference might change with every sample written.
constexpr int kBandRows = 32;
// Largest difference the filters handle.
constexpr float kMaxThreshold = 2047.0f;

// Standard deviation of the luma noise at each scale relative to that at full
// size, and of the chroma noise from half the size on. Fine and coarse grain.
constexpr float kLumaNoise[2][4] = {{1.0f, 0.65f, 0.34f, 0.17f}, {1.0f, 0.85f, 0.61f, 0.38f}};
constexpr float kChromaNoise[2][4] = {{0.9f, 0.62f, 0.36f, 0.2f}, {1.15f, 0.98f, 0.72f, 0.45f}};

float AtGrain(const float (&noise)[2][4], int scale, float grain) {
    return noise[0][scale] + (noise[1][scale] - noise[0][scale]) * grain;
}

struct Tap {
    int x;
    int y;
    int weight;
};
// Binomial weights in a 3x3 and a 5x5 window; the centre has kCenter.
constexpr Tap kNarrow[] = {{-1, -1, 2}, {0, -1, 3}, {1, -1, 2}, {-1, 0, 3},
                           {1, 0, 3},   {-1, 1, 2}, {0, 1, 3},  {1, 1, 2}};
constexpr Tap kWide[] = {{-1, -1, 3}, {0, -1, 4}, {1, -1, 3}, {-1, 0, 4}, {1, 0, 4},  {-1, 1, 3},
                         {0, 1, 4},   {1, 1, 3},  {0, -2, 2}, {0, 2, 2},  {-2, 0, 2}, {2, 0, 2},
                         {-1, -2, 1}, {1, -2, 1}, {-1, 2, 1}, {1, 2, 1},  {-2, -1, 1}, {2, -1, 1},
                         {-2, 1, 1},  {2, 1, 1}};
constexpr int kCenter = 4;
constexpr size_t kMaxTaps = std::size(kWide);

// The filters go through all taps for a few samples at a time, so that the sums
// stay in registers.
using Short8 = int16_t __attribute__((vector_size(16)));
using Int4 = int32_t __attribute__((vector_size(16)));
using Float4 = float __attribute__((vector_size(16)));
constexpr int kLanes = 8;

inline Short8 Load(const int16_t* data) {
    Short8 value;
    memcpy(&value, data, sizeof(value));
    return value;
}
inline void Store(Short8 value, int16_t* data) {
    memcpy(data, &value, sizeof(value));
}
inline Short8 Magnitude(Short8 value) {
    return value < 0 ? -value : value;
}
inline Short8 Larger(Short8 a, Short8 b) {
    return a > b ? a : b;
}
// Both halves of eight 32 bit numbers.
struct Int8 {
    Int4 low;
    Int4 high;
};
inline Int8 Widen(Short8 value) {
    return {__builtin_convertvector(__builtin_shufflevector(value, value, 0, 1, 2, 3), Int4),
            __builtin_convertvector(__builtin_shufflevector(value, value, 4, 5, 6, 7), Int4)};
}
inline Short8 Narrow(const Int8& value) {
    return __builtin_shufflevector(reinterpret_cast<Short8>(value.low),
                                   reinterpret_cast<Short8>(value.high), 0, 2, 4, 6, 8, 10, 12, 14);
}
inline void Add(Short8 value, Int8* sum) {
    const Int8 wide = Widen(value);
    sum->low += wide.low;
    sum->high += wide.high;
}
inline void AddProduct(Short8 a, Short8 b, Int8* sum) {
    const Int8 wide_a = Widen(a);
    const Int8 wide_b = Widen(b);
    sum->low += wide_a.low * wide_b.low;
    sum->high += wide_a.high * wide_b.high;
}
inline Float4 ToFloat(Int4 value) {
    return __builtin_convertvector(value, Float4);
}
inline Int4 ToInt(Float4 value) {
    return __builtin_convertvector(value, Int4);
}
// Samples to process so that a row is complete; the margin takes the excess.
int Padded(int width) {
    return (width + kLanes - 1) / kLanes * kLanes;
}
static_assert(Plane16::kMargin >= kLanes + 2);

struct LumaTap {
    const int16_t* row;
    Short8 weight;
};

// The next kCount x kLanes samples of a row.
template <int kCount>
inline void FilterLumaSamples(const LumaTap* taps, size_t count, const int16_t* limits,
                              const int16_t* centers, int x, float share, int16_t* out) {
    Short8 limit[kCount], center[kCount];
    Int8 sum[kCount], total[kCount];
    for (int i = 0; i < kCount; ++i) {
        limit[i] = Load(limits + x + i * kLanes);
        center[i] = Load(centers + x + i * kLanes);
        sum[i] = {};
        total[i] = Widen(limit[i]);
        total[i].low *= kCenter;
        total[i].high *= kCenter;
    }
    for (const LumaTap* tap = taps; tap != taps + count; ++tap) {
        for (int i = 0; i < kCount; ++i) {
            const Short8 difference = Load(tap->row + x + i * kLanes) - center[i];
            const Short8 weight =
                    Larger(limit[i] - Magnitude(difference), Short8{}) * tap->weight;
            AddProduct(weight, difference, &sum[i]);
            Add(weight, &total[i]);
        }
    }
    for (int i = 0; i < kCount; ++i) {
        const Int8 change = {
                ToInt(ToFloat(sum[i].low) / ToFloat(total[i].low) * share),
                ToInt(ToFloat(sum[i].high) / ToFloat(total[i].high) * share)};
        Store(center[i] + Narrow(change), out + x + i * kLanes);
    }
}

struct ChromaTap {
    const int16_t* y;
    const int16_t* b;
    const int16_t* r;
    Short8 weight;
};

// `luma_scale`: Q13, see FilterChroma().
inline void FilterChromaSamples(const ChromaTap* taps, size_t count, const int16_t* limits,
                                const int16_t* centers_y, const int16_t* centers_b,
                                const int16_t* centers_r, int x, int16_t luma_scale,
                                int16_t* out_b, int16_t* out_r) {
    const Short8 limit = Load(limits + x);
    const Short8 center_y = Load(centers_y + x);
    const Short8 center_b = Load(centers_b + x);
    const Short8 center_r = Load(centers_r + x);
    Int8 sum_b = {}, sum_r = {}, total = Widen(limit);
    total.low *= kCenter;
    total.high *= kCenter;
    for (const ChromaTap* tap = taps; tap != taps + count; ++tap) {
        Short8 dy = Magnitude(Load(tap->y + x) - center_y);
        dy = (dy > 4095 ? Short8{} + 4095 : dy) << 3;
        Int8 scaled = Widen(dy);
        scaled.low = (scaled.low * luma_scale) >> 16;
        scaled.high = (scaled.high * luma_scale) >> 16;
        const Short8 db = Load(tap->b + x) - center_b;
        const Short8 dr = Load(tap->r + x) - center_r;
        const Short8 distance = Larger(Larger(Magnitude(db), Magnitude(dr)), Narrow(scaled));
        const Short8 weight = Larger(limit - distance, Short8{}) * tap->weight;
        AddProduct(weight, db, &sum_b);
        AddProduct(weight, dr, &sum_r);
        Add(weight, &total);
    }
    const Float4 low = 1.0f / ToFloat(total.low);
    const Float4 high = 1.0f / ToFloat(total.high);
    Store(center_b + Narrow({ToInt(ToFloat(sum_b.low) * low), ToInt(ToFloat(sum_b.high) * high)}),
          out_b + x);
    Store(center_r + Narrow({ToInt(ToFloat(sum_r.low) * low), ToInt(ToFloat(sum_r.high) * high)}),
          out_r + x);
}

// A row of `in`. Samples outside the range of their neighbours are noise, or
// defects of the sensor: they become the closest neighbour.
void RemoveSpikes(const Plane16& in, int y, int16_t* __restrict out) {
    const int16_t* __restrict above = in.Nearest(y - 1);
    const int16_t* __restrict row = in.Row(y);
    const int16_t* __restrict below = in.Nearest(y + 1);
    const auto low = [](int16_t a, int16_t b) { return a < b ? a : b; };
    const auto high = [](int16_t a, int16_t b) { return a > b ? a : b; };
    const int width = in.width();
    for (int x = 0; x < width; ++x) {
        const int16_t lowest = low(low(low(above[x - 1], above[x]), low(above[x + 1], row[x - 1])),
                                   low(low(row[x + 1], below[x - 1]), low(below[x], below[x + 1])));
        const int16_t highest =
                high(high(high(above[x - 1], above[x]), high(above[x + 1], row[x - 1])),
                     high(high(row[x + 1], below[x - 1]), high(below[x], below[x + 1])));
        out[x] = high(low(row[x], highest), lowest);
    }
}

template <typename Task>
void ForBands(ThreadPool* pool, int rows, const Task& task) {
    pool->Run((rows + kBandRows - 1) / kBandRows, [&](int band) {
        const int first = band * kBandRows;
        task(first, std::min(first + kBandRows, rows));
    });
}

}  // namespace

void Plane16::Resize(int width, int height) {
    width_ = width;
    height_ = height;
    stride_ = (width + 2 * kMargin + 15) & ~15;
    const size_t needed = static_cast<size_t>(stride_) * height;
    if (data_.size() < needed) data_.resize(needed);
}

void Plane16::FillMargin(int y) {
    int16_t* row = Row(y);
    std::fill(row - kMargin, row, row[0]);
    std::fill(row + width_, row + width_ + kMargin, row[width_ - 1]);
}

void StillDenoise::FillMargins(Plane16* plane) {
    ForBands(pool_, plane->height(), [&](int first, int last) {
        for (int y = first; y < last; ++y) plane->FillMargin(y);
    });
}

void StillDenoise::Halve(const Plane16& in, Plane16* out) {
    out->Resize((in.width() + 1) / 2, (in.height() + 1) / 2);
    ForBands(pool_, out->height(), [&](int first, int last) {
        const int width = out->width();
        for (int y = first; y < last; ++y) {
            const int16_t* __restrict top = in.Nearest(2 * y);
            const int16_t* __restrict bottom = in.Nearest(2 * y + 1);
            int16_t* __restrict row = out->Row(y);
            for (int x = 0; x < width; ++x) {
                row[x] = static_cast<int16_t>(
                        (top[2 * x] + top[2 * x + 1] + bottom[2 * x] + bottom[2 * x + 1] + 2) >> 2);
            }
            out->FillMargin(y);
        }
    });
}

void StillDenoise::AddCoarse(const Plane16& coarse, const Plane16& before, Plane16* fine) {
    ForBands(pool_, fine->height(), [&](int first, int last) {
        const int width = coarse.width();
        const int pairs = fine->width() / 2;
        std::vector<int16_t> storage(width + 2);
        int16_t* __restrict change = storage.data() + 1;
        for (int y = first; y < last; ++y) {
            // Bilinear: 3/4 of the nearer row and column, 1/4 of the other.
            const int near = y / 2;
            const int far = y % 2 == 0 ? near - 1 : near + 1;
            const int16_t* __restrict near_new = coarse.Nearest(near);
            const int16_t* __restrict near_old = before.Nearest(near);
            const int16_t* __restrict far_new = coarse.Nearest(far);
            const int16_t* __restrict far_old = before.Nearest(far);
            for (int x = -1; x <= width; ++x) {
                change[x] = static_cast<int16_t>(3 * (near_new[x] - near_old[x]) +
                                                 (far_new[x] - far_old[x]));
            }
            int16_t* __restrict row = fine->Row(y);
            for (int x = 0; x < pairs; ++x) {
                row[2 * x] = static_cast<int16_t>(
                        row[2 * x] + ((3 * change[x] + change[x - 1] + 8) >> 4));
                row[2 * x + 1] = static_cast<int16_t>(
                        row[2 * x + 1] + ((3 * change[x] + change[x + 1] + 8) >> 4));
            }
            if (fine->width() % 2 != 0) {
                const int x = pairs;
                row[2 * x] = static_cast<int16_t>(
                        row[2 * x] + ((3 * change[x] + change[x - 1] + 8) >> 4));
            }
            fine->FillMargin(y);
        }
    });
}

void StillDenoise::FilterLuma(const Plane16& in, const Plane16& sigma, int sigma_shift,
                              float strength, float share, bool wide, Plane16* out) {
    out->Resize(in.width(), in.height());
    const Tap* taps = wide ? kWide : kNarrow;
    const size_t count = wide ? std::size(kWide) : std::size(kNarrow);
    ForBands(pool_, in.height(), [&](int first, int last) {
        const int width = in.width();
        const int padded = Padded(width);
        std::vector<int16_t> limits(padded, 1), centers(padded);
        const float sigmas = strength;
        const float removed = share;
        LumaTap rows[kMaxTaps];
        for (size_t i = 0; i < count; ++i) {
            rows[i].weight = Short8{} + static_cast<int16_t>(taps[i].weight);
        }
        for (int y = first; y < last; ++y) {
            const int16_t* __restrict noise = sigma.Nearest(y >> sigma_shift);
            int16_t* __restrict limit = limits.data();
            if (sigma_shift > 0) {
                for (int x = 0; x < width / 2; ++x) {
                    const float value = std::min(noise[x] * sigmas + 1.0f, kMaxThreshold);
                    limit[2 * x] = limit[2 * x + 1] = static_cast<int16_t>(value);
                }
                if (width % 2 != 0) limit[width - 1] = limit[width - 2];
            } else {
                for (int x = 0; x < width; ++x) {
                    limit[x] = static_cast<int16_t>(
                            std::min(noise[x] * sigmas + 1.0f, kMaxThreshold));
                }
            }
            RemoveSpikes(in, y, centers.data());
            for (size_t i = 0; i < count; ++i) {
                rows[i].row = in.Nearest(y + taps[i].y) + taps[i].x;
            }
            int16_t* const row = out->Row(y);
            int x = 0;
            for (; x + 2 * kLanes <= padded; x += 2 * kLanes) {
                FilterLumaSamples<2>(rows, count, limits.data(), centers.data(), x, removed, row);
            }
            if (x < padded) {
                FilterLumaSamples<1>(rows, count, limits.data(), centers.data(), x, removed, row);
            }
            out->FillMargin(y);
        }
    });
}

void StillDenoise::FilterChroma(const Plane16& luma, const Plane16& cb, const Plane16& cr,
                                const Plane16& sigma, float strength, float luma_strength,
                                bool wide, Plane16* out_cb, Plane16* out_cr) {
    out_cb->Resize(cb.width(), cb.height());
    out_cr->Resize(cb.width(), cb.height());
    const Tap* taps = wide ? kWide : kNarrow;
    const size_t count = wide ? std::size(kWide) : std::size(kNarrow);
    // Differences are compared with those of the luma after scaling them by
    // this (Q13).
    const int16_t luma_scale = static_cast<int16_t>(
            std::lround(std::min(strength / luma_strength, 3.9f) * (1 << 13)));
    ForBands(pool_, cb.height(), [&](int first, int last) {
        const int width = cb.width();
        const int16_t scale_y = luma_scale;
        const int padded = Padded(width);
        std::vector<int16_t> limits(padded, 1), centers_b(padded), centers_r(padded);
        const float sigmas = strength;
        ChromaTap rows[kMaxTaps];
        for (size_t i = 0; i < count; ++i) {
            rows[i].weight = Short8{} + static_cast<int16_t>(taps[i].weight);
        }
        for (int y = first; y < last; ++y) {
            const int16_t* __restrict noise = sigma.Row(y);
            int16_t* __restrict limit = limits.data();
            for (int x = 0; x < width; ++x) {
                limit[x] =
                        static_cast<int16_t>(std::min(noise[x] * sigmas + 1.0f, kMaxThreshold));
            }
            RemoveSpikes(cb, y, centers_b.data());
            RemoveSpikes(cr, y, centers_r.data());
            for (size_t i = 0; i < count; ++i) {
                const Tap& tap = taps[i];
                rows[i].y = luma.Nearest(y + tap.y) + tap.x;
                rows[i].b = cb.Nearest(y + tap.y) + tap.x;
                rows[i].r = cr.Nearest(y + tap.y) + tap.x;
            }
            for (int x = 0; x < padded; x += kLanes) {
                FilterChromaSamples(rows, count, limits.data(), luma.Row(y), centers_b.data(),
                                    centers_r.data(), x, scale_y, out_cb->Row(y), out_cr->Row(y));
            }
            out_cb->FillMargin(y);
            out_cr->FillMargin(y);
        }
    });
}

void StillDenoise::Run(const Strength& strength, Plane16* luma, Plane16* cb, Plane16* cr,
                       Plane16* sigma) {
    FillMargins(luma);
    FillMargins(cb);
    FillMargins(cr);
    FillMargins(sigma);

    // Index 0 is half the size of the image.
    Halve(*luma, &luma_[0]);
    for (int i = 1; i < kChromaScales; ++i) {
        Halve(luma_[i - 1], &luma_[i]);
        Halve(i == 1 ? *sigma : sigma_[i - 1], &sigma_[i]);
        Halve(i == 1 ? *cb : cb_[i - 1], &cb_[i]);
        Halve(i == 1 ? *cr : cr_[i - 1], &cr_[i]);
    }

    for (int i = kLumaScales - 1; i >= 0; --i) {
        const Plane16& noise = i == 0 ? *sigma : sigma_[i];
        const Plane16* source = &luma_[i];
        if (i < kLumaScales - 1) {
            scratch_ = luma_[i];
            AddCoarse(filtered_luma_[i + 1], luma_[i + 1], &scratch_);
            source = &scratch_;
        }
        FilterLuma(*source, noise, 0, strength.luma * AtGrain(kLumaNoise, i + 1, strength.grain), strength.luma_share,
                   true, &filtered_luma_[i]);
    }
    AddCoarse(filtered_luma_[0], luma_[0], luma);
    FilterLuma(*luma, *sigma, 1, strength.luma, strength.luma_share, false, &scratch_);
    std::swap(*luma, scratch_);

    for (int i = kChromaScales - 1; i >= 0; --i) {
        Plane16* fine_b = i == 0 ? cb : &cb_[i];
        Plane16* fine_r = i == 0 ? cr : &cr_[i];
        Plane16 before_b, before_r;
        if (i < kChromaScales - 1) {
            // The scale above needs this one as it was.
            if (i > 0) {
                before_b = *fine_b;
                before_r = *fine_r;
            }
            AddCoarse(filtered_cb_[i + 1], cb_[i + 1], fine_b);
            AddCoarse(filtered_cr_[i + 1], cr_[i + 1], fine_r);
        }
        FilterChroma(i < kLumaScales ? filtered_luma_[i] : luma_[i], *fine_b, *fine_r,
                     i == 0 ? *sigma : sigma_[i], strength.chroma * AtGrain(kChromaNoise, i, strength.grain),
                     1.5f * strength.luma * AtGrain(kLumaNoise, std::min(i + 1, 3), strength.grain), i > 0,
                     &filtered_cb_[i], &filtered_cr_[i]);
        if (i > 0 && i < kChromaScales - 1) {
            std::swap(*fine_b, before_b);
            std::swap(*fine_r, before_r);
        }
    }
    std::swap(*cb, filtered_cb_[0]);
    std::swap(*cr, filtered_cr_[0]);
}

}  // namespace aidl::android::hardware::camera::mainline
