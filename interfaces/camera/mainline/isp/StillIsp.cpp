/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

// The still capture side of SoftIsp. Unlike for video, values below black are
// kept until the noise is gone (cutting them off tints dark areas), and images
// have 12 bits until the end.

#include "isp/SoftIsp.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <utility>

#include "isp/StillDenoise.h"
#include "isp/ToneMap.h"

namespace aidl::android::hardware::camera::mainline {

namespace {

constexpr int kLinearMax = (1 << 14) - 1;
// Lowest linear value below black.
constexpr int kLinearMin = -2048;
constexpr int kBandRows = 64;
constexpr int kMargin = 2;
constexpr int kCcmShift = 12;
// Fraction bits of the 8 bit levels.
constexpr int kLevelShift = 4;
constexpr int kLevelMax = 255 << kLevelShift;
// Columns of the grid shadows are lifted on.
constexpr int kLiftColumns = 180;
// Rows that share gains.
constexpr int kGainRows = 8;
// Luma noise after demosaicing relative to that of a green sample.
constexpr double kLumaNoise = 1.2;
// Total gains the noise is tabulated for: powers of two in steps of a quarter,
// from 1/4 on.
constexpr int kGainSteps = 4;
constexpr int kLowestGain = -2;
constexpr int kNoiseGains = 10 * kGainSteps;

int Reflect(int i, int n) {
    return i < 0 ? -i : i >= n ? 2 * n - 2 - i : i;
}

inline int16_t Limit(int value) {
    return static_cast<int16_t>(std::clamp(value, kLinearMin, kLinearMax));
}

// Index of SoftIsp::Still::noise.
inline int GainIndex(float gain) {
    // The exponent and the top bits of the mantissa: close enough to log2.
    const uint32_t bits = std::bit_cast<uint32_t>(gain);
    const int quarters = static_cast<int>(bits >> 21) - (127 + kLowestGain) * kGainSteps;
    return std::clamp(quarters, 0, kNoiseGains - 1);
}

// Demosaics (Malvar-He-Cutler) a row of samples whose even columns are red or
// blue, `other`, or green, with `kGreenFirst`.
template <bool kGreenFirst>
void DemosaicRow(const int16_t* row, int stride, int width, int16_t* __restrict same,
                 int16_t* __restrict green, int16_t* __restrict other) {
    const int16_t* __restrict n2 = row - 2 * stride;
    const int16_t* __restrict n1 = row - stride;
    const int16_t* __restrict c = row;
    const int16_t* __restrict s1 = row + stride;
    const int16_t* __restrict s2 = row + 2 * stride;
    constexpr int kGreen = kGreenFirst ? 0 : 1;
    constexpr int kColor = 1 - kGreen;
    for (int i = 0; i < width / 2; ++i) {
        const int g = 2 * i + kGreen;
        const int diagonal = n1[g - 1] + n1[g + 1] + s1[g - 1] + s1[g + 1];
        const int side = c[g - 2] + c[g + 2];
        const int above = n2[g] + s2[g];
        const int horizontal = 10 * c[g] + 8 * (c[g - 1] + c[g + 1]) - 2 * side - 2 * diagonal + above;
        const int vertical = 10 * c[g] + 8 * (n1[g] + s1[g]) - 2 * above - 2 * diagonal + side;
        same[g] = Limit((horizontal + 8) >> 4);
        green[g] = c[g];
        other[g] = Limit((vertical + 8) >> 4);

        const int k = 2 * i + kColor;
        const int axial = n1[k] + s1[k] + c[k - 1] + c[k + 1];
        const int axial2 = n2[k] + s2[k] + c[k - 2] + c[k + 2];
        const int corners = n1[k - 1] + n1[k + 1] + s1[k - 1] + s1[k + 1];
        same[k] = c[k];
        green[k] = Limit((8 * c[k] + 4 * axial - 2 * axial2 + 8) >> 4);
        other[k] = Limit((12 * c[k] + 4 * corners - 3 * axial2 + 8) >> 4);
    }
}

}  // namespace

struct SoftIsp::Still {
    explicit Still(ThreadPool* pool) : denoise(pool) {}

    LocalToneMap tones;
    StillDenoise denoise;
    // In samples, of the grid of `tones`.
    int cell = 0;
    // 12 bit levels by linear value, from kLinearMin on, per colour.
    std::array<std::vector<int16_t>, 3> curves;
    // Standard deviation of the luma noise, by total gain and 8 bit luma.
    std::array<std::array<int16_t, 256>, kNoiseGains> noise{};
    Plane16 luma;
    Plane16 cb;
    Plane16 cr;
    Plane16 sigma;
};

ThreadPool* SoftIsp::Pool() {
    if (pool_ == nullptr) pool_ = std::make_unique<ThreadPool>();
    return pool_.get();
}

std::unique_ptr<FrameMerger> SoftIsp::StartMerger(const CaptureFormat& format,
                                                  const RawImage& reference,
                                                  double analogue_gain) {
    const auto bayer = GetBayerFormat(format.fourcc);
    if (!bayer.has_value() || bayer->bits > FrameMerger::kMaxInputBits) return nullptr;
    auto merger = std::make_unique<FrameMerger>(Pool());
    const int black = tuning_.black_level.value_or(16 << (bayer->bits - 8));
    merger->Start(reference, bayer->bits, black, tuning_.noise, std::max(analogue_gain, 1.0));
    return merger;
}

bool SoftIsp::ProcessStill(const CaptureFormat& format, const RawImage& raw,
                           const IspParams& params, I420Image* out, std::optional<Rect> roi) {
    const auto bayer = GetBayerFormat(format.fourcc);
    return bayer.has_value() && ProcessStill(*bayer, raw, bayer->bits, nullptr, params, out, roi);
}

bool SoftIsp::ProcessStill(const CaptureFormat& format, const RawImage& average,
                           const FrameMerger& merger, const IspParams& params, I420Image* out,
                           std::optional<Rect> roi) {
    const auto bayer = GetBayerFormat(format.fourcc);
    return bayer.has_value() &&
           ProcessStill(*bayer, average, FrameMerger::kBits, &merger, params, out, roi);
}

bool SoftIsp::ProcessStill(const BayerFormat& bayer, const RawImage& raw, int bits,
                           const FrameMerger* merger, const IspParams& params, I420Image* out,
                           const std::optional<Rect>& roi) {
    const int width = raw.size.width;
    const int height = raw.size.height;
    if (width < 16 || height < 16 || width % 2 != 0 || height % 2 != 0 ||
        raw.samples.size() < static_cast<size_t>(width) * height) {
        return false;
    }
    Pool();
    Prepare(bayer, width, height, params);
    hot_pixel_threshold_ = HotPixelThreshold(
            params.look.hot_pixel, std::max(params.analogue_gain * params.digital_gain, 1.0),
            tuning_.noise);
    hot_pixel_hq_ = params.look.hot_pixel == IspLook::HotPixelMode::kHighQuality;
    if (still_ == nullptr) still_ = std::make_shared<Still>(pool_.get());
    Still& still = *still_;

    Rect window = {0, 0, width, height};
    if (roi.has_value()) {
        window.x = std::clamp(roi->x & ~1, 0, width - 16);
        window.y = std::clamp(roi->y & ~1, 0, height - 16);
        window.width = std::clamp((roi->width + 1) & ~1, 16, width - window.x);
        window.height = std::clamp((roi->height + 1) & ~1, 16, height - window.y);
    }

    const bool own_curves = std::any_of(params.look.curves.begin(), params.look.curves.end(),
                                        [](const auto& curve) { return !curve.empty(); });
    const double contrast = std::clamp(
            static_cast<double>(tuning_.contrast) + params.look.contrast_delta, 0.0, 1.0);
    const auto level = [&](int channel, double linear) {
        // Odd, so that noise around black stays around black.
        const double value =
                ToneCurve(std::abs(linear), contrast, params.look.curves[channel]);
        return linear < 0.0 && !own_curves ? -value : value;
    };
    for (int channel = 0; channel < 3; ++channel) {
        auto& curve = still.curves[channel];
        curve.resize(kLinearMax - kLinearMin + 1);
        for (int i = kLinearMin; i <= kLinearMax; ++i) {
            curve[i - kLinearMin] = static_cast<int16_t>(std::lround(
                    std::clamp(level(channel, static_cast<double>(i) / kLinearMax), -1.0, 1.0) *
                    kLevelMax));
        }
    }

    const double analogue = std::max(params.analogue_gain, 1.0);
    const double range = (1 << bayer.bits) - 1 - black_;
    const double shot = tuning_.noise.shot * analogue;
    const double read =
            tuning_.noise.read * analogue * analogue + 1.0 / (12.0 * range * range);
    std::array<double, 256> levels;
    for (int i = 0, linear = 0; i < 256; ++i) {
        const double wanted = std::max(i - 16, 0) / 219.0;
        while (linear < kLinearMax && level(1, static_cast<double>(linear) / kLinearMax) < wanted) {
            ++linear;
        }
        levels[i] = static_cast<double>(linear) / kLinearMax;
    }
    pool_->Run(kNoiseGains, [&](int index) {
        const double gain = std::exp2(static_cast<double>(index) / kGainSteps + kLowestGain);
        for (int i = 0; i < 256; ++i) {
            const double linear = levels[i];
            const double sigma = kLumaNoise * std::sqrt(shot * gain * linear + read * gain * gain);
            // The curve is far from straight over the range of the noise.
            const double swing = level(1, std::min(linear + sigma, 1.0)) - level(1, linear - sigma);
            still.noise[index][i] = static_cast<int16_t>(
                    std::clamp(std::abs(swing) / 2 * (219 << kLevelShift), 0.0, 1023.0));
        }
    });

    // From samples without black level to linear values, for gains of RowGains().
    const float scale = 1.0f / static_cast<float>(1 << (10 + bits - bayer.bits));
    const float black = static_cast<float>(black_ << (bits - bayer.bits));
    MapStillTones(bayer, raw, black, scale, own_curves ? 1.0 : params.shadow_lift);

    still.luma.Resize(window.width, window.height);
    still.cb.Resize(window.width / 2, window.height / 2);
    still.cr.Resize(window.width / 2, window.height / 2);
    still.sigma.Resize(window.width / 2, window.height / 2);
    const int bands = (window.height + kBandRows - 1) / kBandRows;
    pool_->Run(bands, [&](int band) {
        DevelopStillBand(bayer, raw, black, scale, merger, window, band * kBandRows,
                         std::min((band + 1) * kBandRows, window.height));
    });

    if (params.look.denoise && tuning_.luma_denoise > 0.0f) {
        still.denoise.Run({.grain = tuning_.Grain(width, height)}, &still.luma, &still.cb, &still.cr, &still.sigma);
    } else {
        pool_->Run(bands, [&](int band) {
            for (int y = band * kBandRows; y < std::min((band + 1) * kBandRows, window.height);
                 ++y) {
                still.luma.FillMargin(y);
            }
        });
    }

    out->Resize(window.width, window.height);
    out->full_range = false;
    pool_->Run(bands, [&](int band) {
        FinishStillBand(band * kBandRows, std::min((band + 1) * kBandRows, window.height), out);
    });
    return true;
}

void SoftIsp::MapStillTones(const BayerFormat& bayer, const RawImage& raw, float black,
                            float scale, double lift) {
    Still& still = *still_;
    still.cell = std::max(8, raw.size.width / kLiftColumns & ~1);
    if (lift <= 1.0) {
        still.tones.Build({}, 0, 0, 1.0);
        return;
    }
    const int cell = still.cell;
    const int columns = (raw.size.width + cell - 1) / cell;
    const int rows = (raw.size.height + cell - 1) / cell;
    // Luma weights of the samples, by the colour.
    const float weights[4] = {0.299f, 0.2935f, 0.2935f, 0.114f};
    std::vector<float> luminance(static_cast<size_t>(columns) * rows);
    pool_->Run(rows, [&](int row) {
        std::vector<uint32_t> gains(raw.size.width);
        std::vector<float> sums(columns, 0.0f);
        const int first = row * cell;
        const int last = std::min(first + cell, raw.size.height);
        int lines = 0;
        for (int parity = 0; parity < 2; ++parity) {
            const int even = static_cast<int>(bayer.ColorAt(0, parity));
            const int odd = static_cast<int>(bayer.ColorAt(1, parity));
            RowGains(std::min((first + last) / 2 & ~1, raw.size.height - 2) + parity, even, odd,
                     gains.data());
            // Every fourth pair of rows tells enough.
            for (int y = first + parity; y < last; y += 8) {
                const uint16_t* __restrict in =
                        raw.samples.data() + static_cast<size_t>(y) * raw.size.width;
                for (int column = 0; column < columns; ++column) {
                    const int x0 = column * cell;
                    const int x1 = std::min(x0 + cell, raw.size.width);
                    float sum[2] = {0.0f, 0.0f};
                    for (int x = x0; x < x1; x += 2) {
                        sum[0] += in[x];
                        sum[1] += in[x + 1];
                    }
                    const float pairs = (x1 - x0) / 2.0f;
                    sums[column] += (sum[0] / pairs - black) * gains[x0] * weights[even] +
                                    (sum[1] / pairs - black) * gains[x0 + 1] * weights[odd];
                }
                lines += parity;
            }
        }
        for (int column = 0; column < columns; ++column) {
            luminance[static_cast<size_t>(row) * columns + column] =
                    sums[column] * scale / (std::max(lines, 1) * kLinearMax);
        }
    });
    still.tones.Build(luminance, columns, rows, lift);
}

void SoftIsp::DevelopStillBand(const BayerFormat& bayer, const RawImage& raw, float black,
                               float scale, const FrameMerger* merger, const Rect& roi, int y0,
                               int y1) {
    Still& still = *still_;
    const int width = roi.width;
    const int padded = width + 2 * kMargin;
    const int rows = y1 - y0 + 2 * kMargin;
    std::vector<int16_t> linear(static_cast<size_t>(rows) * padded);
    std::vector<uint32_t> gains[2];
    std::vector<float> factors[2];
    int group[2] = {-1, -1};
    const auto update_gains = [&](int y) {
        const int parity = y & 1;
        if (group[parity] == y / kGainRows) return;
        group[parity] = y / kGainRows;
        gains[parity].resize(width_);
        factors[parity].resize(padded);
        const int middle = std::min(group[parity] * kGainRows + kGainRows / 2 + parity,
                                    static_cast<int>(height_) - 1);
        RowGains(middle, static_cast<int>(bayer.ColorAt(0, y)),
                 static_cast<int>(bayer.ColorAt(1, y)), gains[parity].data());
        for (int x = 0; x < padded; ++x) {
            factors[parity][x] =
                    gains[parity][Reflect(roi.x + x - kMargin, static_cast<int>(width_))] * scale;
        }
    };
    for (int i = 0; i < rows; ++i) {
        const int y = Reflect(roi.y + y0 - kMargin + i, static_cast<int>(height_));
        update_gains(y);
        const uint16_t* __restrict in =
                raw.samples.data() + static_cast<size_t>(y) * raw.size.width + roi.x;
        int16_t* __restrict out = linear.data() + static_cast<size_t>(i) * padded + kMargin;
        const float* __restrict factor = factors[y & 1].data() + kMargin;
        for (int x = 0; x < width; ++x) {
            const float value = (in[x] - black) * factor[x];
            out[x] = static_cast<int16_t>(std::min(std::max(value, static_cast<float>(kLinearMin)),
                                                   static_cast<float>(kLinearMax)));
        }
        for (const int x : {-2, -1, width, width + 1}) {
            const int source = Reflect(roi.x + x, static_cast<int>(width_)) - roi.x;
            out[x] = Limit(static_cast<int>((in[source] - black) * factor[x]));
        }
    }
    if (hot_pixel_threshold_ > 0) {
        for (int y = y0; y < y1; ++y) {
            CorrectHotPixelsRow(
                    linear.data() + static_cast<size_t>(y - y0 + kMargin) * padded + kMargin,
                    padded, width, hot_pixel_threshold_, hot_pixel_hq_);
        }
    }

    std::vector<int16_t> storage(static_cast<size_t>(width) * 4);
    int16_t* const red = storage.data();
    int16_t* const green = red + width;
    int16_t* const blue = green + width;
    // Two pixels share a lift.
    const int half = width / 2;
    int16_t* const luminance = blue + width;
    int16_t* const largest = luminance + half;
    std::vector<uint16_t> lift(half, 1 << LocalToneMap::kGainShift);
    std::vector<int32_t> lift_weights(half), lift_offsets(half);
    std::vector<int32_t> color_sums(static_cast<size_t>(width / 2) * 3);
    int lift_group = -1;
    // Of the noise that the average of several frames has, by tile.
    std::vector<float> shares;

    for (int y = y0; y < y1; ++y) {
        const int16_t* row =
                linear.data() + static_cast<size_t>(y - y0 + kMargin) * padded + kMargin;
        switch (bayer.ColorAt(0, y)) {
            case BayerColor::kRed:
                DemosaicRow<false>(row, padded, width, red, green, blue);
                break;
            case BayerColor::kGreenRed:
                DemosaicRow<true>(row, padded, width, red, green, blue);
                break;
            case BayerColor::kGreenBlue:
                DemosaicRow<true>(row, padded, width, blue, green, red);
                break;
            case BayerColor::kBlue:
                DemosaicRow<false>(row, padded, width, blue, green, red);
                break;
        }
        if (!identity_ccm_) {
            int16_t* __restrict r = red;
            int16_t* __restrict g = green;
            int16_t* __restrict b = blue;
            const std::array<int32_t, 9> m = ccm_;
            constexpr int kHalf = 1 << (kCcmShift - 1);
            for (int x = 0; x < width; ++x) {
                const int in_r = r[x], in_g = g[x], in_b = b[x];
                r[x] = Limit((m[0] * in_r + m[1] * in_g + m[2] * in_b + kHalf) >> kCcmShift);
                g[x] = Limit((m[3] * in_r + m[4] * in_g + m[5] * in_b + kHalf) >> kCcmShift);
                b[x] = Limit((m[6] * in_r + m[7] * in_g + m[8] * in_b + kHalf) >> kCcmShift);
            }
        }
        if (still.tones.active()) {
            const int absolute = roi.y + y;
            if (absolute / kGainRows != lift_group) {
                lift_group = absolute / kGainRows;
                const double cell = still.cell;
                still.tones.RowCoefficients((lift_group + 0.5) * kGainRows / cell - 0.5,
                                            (roi.x + 1.0) / cell - 0.5, 2.0 / cell, half,
                                            lift_weights.data(), lift_offsets.data());
            }
            {
                const int16_t* __restrict r = red;
                const int16_t* __restrict g = green;
                const int16_t* __restrict b = blue;
                int16_t* __restrict mean = luminance;
                int16_t* __restrict top = largest;
                for (int x = 0; x < half; ++x) {
                    const int16_t pr = static_cast<int16_t>((r[2 * x] + r[2 * x + 1]) >> 1);
                    const int16_t pg = static_cast<int16_t>((g[2 * x] + g[2 * x + 1]) >> 1);
                    const int16_t pb = static_cast<int16_t>((b[2 * x] + b[2 * x + 1]) >> 1);
                    mean[x] = static_cast<int16_t>((5 * pr + 9 * pg + 2 * pb) >> 4);
                    const int16_t rg = pr > pg ? pr : pg;
                    top[x] = rg > pb ? rg : pb;
                }
            }
            still.tones.RowGains(luminance, largest, lift_weights.data(), lift_offsets.data(),
                                 half, lift.data());
            for (int16_t* channel : {red, green, blue}) {
                int16_t* __restrict values = channel;
                const uint16_t* __restrict gain = lift.data();
                for (int x = 0; x < half; ++x) {
                    values[2 * x] = Limit((values[2 * x] * gain[x]) >> LocalToneMap::kGainShift);
                    values[2 * x + 1] =
                            Limit((values[2 * x + 1] * gain[x]) >> LocalToneMap::kGainShift);
                }
            }
        }
        for (int channel = 0; channel < 3; ++channel) {
            int16_t* values = channel == 0 ? red : channel == 1 ? green : blue;
            const int16_t* curve = still.curves[channel].data() - kLinearMin;
            for (int x = 0; x < width; ++x) values[x] = curve[values[x]];
        }

        const int16_t* __restrict r = red;
        const int16_t* __restrict g = green;
        const int16_t* __restrict b = blue;
        int16_t* __restrict luma = still.luma.Row(y);
        for (int x = 0; x < width; ++x) {
            luma[x] = static_cast<int16_t>((66 * r[x] + 129 * g[x] + 25 * b[x] + 128) >> 8);
        }
        int32_t* __restrict sum_r = color_sums.data();
        int32_t* __restrict sum_g = sum_r + half;
        int32_t* __restrict sum_b = sum_g + half;
        if (y % 2 == 0) {
            for (int x = 0; x < half; ++x) {
                sum_r[x] = r[2 * x] + r[2 * x + 1];
                sum_g[x] = g[2 * x] + g[2 * x + 1];
                sum_b[x] = b[2 * x] + b[2 * x + 1];
            }
            continue;
        }
        int16_t* __restrict cb = still.cb.Row(y / 2);
        int16_t* __restrict cr = still.cr.Row(y / 2);
        for (int x = 0; x < half; ++x) {
            const int pr = sum_r[x] + r[2 * x] + r[2 * x + 1];
            const int pg = sum_g[x] + g[2 * x] + g[2 * x + 1];
            const int pb = sum_b[x] + b[2 * x] + b[2 * x + 1];
            cb[x] = static_cast<int16_t>((-38 * pr - 74 * pg + 112 * pb + 512) >> 10);
            cr[x] = static_cast<int16_t>((112 * pr - 94 * pg - 18 * pb + 512) >> 10);
        }

        // From the gain of a green sample (see RowGains()) and the lift to that of
        // the whole range.
        const float to_gain = static_cast<float>((1 << bayer.bits) - 1 - black_) /
                              (1024.0f * kLinearMax * (1 << LocalToneMap::kGainShift));
        const int green_offset = bayer.ColorAt(0, y) == BayerColor::kGreenRed ||
                                                 bayer.ColorAt(0, y) == BayerColor::kGreenBlue
                                         ? 0
                                         : 1;
        const uint32_t* __restrict row_gain =
                gains[(roi.y + y) & 1].data() + roi.x + green_offset;
        const int16_t* __restrict above = still.luma.Row(y - 1);
        int16_t* __restrict sigma = still.sigma.Row(y / 2);
        constexpr int kTile = FrameMerger::kTile;
        if (merger != nullptr && (y == y0 + 1 || (roi.y + y) % kTile == 1)) {
            const float* counts = merger->frame_counts().data() +
                                  static_cast<size_t>((roi.y + y) / kTile) * merger->columns();
            shares.resize(merger->columns());
            for (int i = 0; i < merger->columns(); ++i) {
                shares[i] = 1.0f / std::sqrt(std::max(counts[i], 1.0f));
            }
        }
        for (int x = 0; x < half; ++x) {
            const int mean = (above[2 * x] + above[2 * x + 1] + luma[2 * x] + luma[2 * x + 1]) >>
                             (2 + kLevelShift);
            const int level = std::clamp(mean + 16, 0, 255);
            const float total = static_cast<float>(row_gain[2 * x]) * lift[x] * to_gain;
            const float noise = still.noise[GainIndex(total)][level];
            sigma[x] = static_cast<int16_t>(
                    shares.empty() ? noise : noise * shares[(roi.x + 2 * x) / kTile]);
        }
    }
}

void SoftIsp::FinishStillBand(int y0, int y1, I420Image* out) {
    const Still& still = *still_;
    const int width = out->width();
    const int amount =
            params_->look.sharpen ? static_cast<int>(std::lround(tuning_.sharpen * 256)) : 0;
    const int smallest = tuning_.sharpen_threshold << kLevelShift;
    constexpr int kHalf = 1 << (kLevelShift - 1);
    for (int y = y0; y < y1; ++y) {
        const int16_t* __restrict above = still.luma.Nearest(y - 1);
        const int16_t* __restrict row = still.luma.Row(y);
        const int16_t* __restrict below = still.luma.Nearest(y + 1);
        const int16_t* __restrict sigma = still.sigma.Row(y / 2);
        uint8_t* __restrict dst = out->y() + static_cast<size_t>(y) * out->y_stride();
        for (int x = 0; x < width; ++x) {
            const int smooth = (above[x - 1] + 2 * above[x] + above[x + 1] + 2 * row[x - 1] +
                                4 * row[x] + 2 * row[x + 1] + below[x - 1] + 2 * below[x] +
                                below[x + 1] + 8) >> 4;
            const int detail = row[x] - smooth;
            // What the noise reduction left of the noise is not detail.
            const int threshold = std::max<int>(smallest, sigma[x / 2] >> 1);
            const int magnitude = std::max(std::abs(detail) - threshold, 0);
            const int change = (magnitude * amount) >> 8;
            const int value = row[x] + (detail < 0 ? -change : change);
            dst[x] = static_cast<uint8_t>(
                    std::clamp(((value + kHalf) >> kLevelShift) + 16, 16, 235));
        }
    }
    const double saturation = std::clamp<double>(
            tuning_.saturation.value_or(tuning_.ccm.has_value() ? 1.0 : kSaturation) *
                    params_->look.saturation_scale,
            0.0, 4.0);
    const int factor = static_cast<int>(std::lround(saturation * 256));
    const auto finish = [&](const int16_t* __restrict in, uint8_t* __restrict dst) {
        for (int x = 0; x < width / 2; ++x) {
            dst[x] = static_cast<uint8_t>(std::clamp(
                    ((in[x] * factor + (kHalf << 8)) >> (8 + kLevelShift)) + 128, 16, 240));
        }
    };
    for (int y = y0 / 2; y < y1 / 2; ++y) {
        finish(still.cb.Row(y), out->u() + static_cast<size_t>(y) * out->uv_stride());
        finish(still.cr.Row(y), out->v() + static_cast<size_t>(y) * out->uv_stride());
    }
}

}  // namespace aidl::android::hardware::camera::mainline
