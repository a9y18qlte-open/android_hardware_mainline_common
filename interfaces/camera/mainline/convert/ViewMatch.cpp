/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#include "convert/ViewMatch.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>

namespace aidl::android::hardware::camera::mainline {

namespace {

constexpr int32_t kWidth = ViewSketch::kWidth;
constexpr int32_t kHeight = ViewSketch::kHeight;
// Largest shift looked for.
constexpr int32_t kRangeX = 12;
constexpr int32_t kRangeY = 10;
// Lowest correlation of views of the same scene.
constexpr double kMinCorrelation = 0.5;
// Edges stronger than this (as a ratio of brightness) count the same.
constexpr float kMaxEdge = 0.4f;
// Samples per direction averaged for a pixel.
constexpr int32_t kSamples = 3;

double Correlation(const std::vector<float>& a, const std::vector<float>& b, int32_t dx,
                   int32_t dy) {
    float sum_a = 0, sum_b = 0, sum_aa = 0, sum_bb = 0, sum_ab = 0;
    // The same pixels of `a` for every shift.
    for (int32_t y = kRangeY + 1; y < kHeight - kRangeY - 1; ++y) {
        const float* row_a = &a[y * kWidth];
        const float* row_b = &b[(y + dy) * kWidth + dx];
        for (int32_t x = kRangeX + 1; x < kWidth - kRangeX - 1; ++x) {
            sum_a += row_a[x];
            sum_b += row_b[x];
            sum_aa += row_a[x] * row_a[x];
            sum_bb += row_b[x] * row_b[x];
            sum_ab += row_a[x] * row_b[x];
        }
    }
    const double n = (kHeight - 2.0 * kRangeY - 2) * (kWidth - 2.0 * kRangeX - 2);
    const double var_a = sum_aa - sum_a * sum_a / n;
    const double var_b = sum_bb - sum_b * sum_b / n;
    if (var_a <= 1e-3 || var_b <= 1e-3) return 0.0;
    return (sum_ab - sum_a * sum_b / n) / std::sqrt(var_a * var_b);
}

// Where between two neighbours the maximum is.
double Peak(double before, double at, double after) {
    const double curve = before - 2.0 * at + after;
    return curve < 0.0 ? std::clamp(0.5 * (before - after) / curve, -0.5, 0.5) : 0.0;
}

}  // namespace

ViewSketch SketchView(const I420Image& image, const Rect& region) {
    if (region.width < kWidth || region.height < kHeight || region.x < 0 || region.y < 0 ||
        region.x + region.width > image.width() || region.y + region.height > image.height()) {
        return {};
    }
    std::vector<float> luma(static_cast<size_t>(kWidth) * kHeight);
    for (int32_t y = 0; y < kHeight; ++y) {
        for (int32_t x = 0; x < kWidth; ++x) {
            int32_t sum = 0;
            for (int32_t j = 0; j < kSamples; ++j) {
                const int32_t row = region.y + (y * kSamples + j) * region.height /
                                                       (kHeight * kSamples);
                const uint8_t* line = image.y() + static_cast<ptrdiff_t>(row) * image.y_stride();
                for (int32_t i = 0; i < kSamples; ++i) {
                    sum += line[region.x +
                                (x * kSamples + i) * region.width / (kWidth * kSamples)];
                }
            }
            luma[y * kWidth + x] =
                    std::log(static_cast<float>(sum) / (kSamples * kSamples) + 8.0f);
        }
    }
    ViewSketch sketch;
    sketch.edges.assign(luma.size(), 0.0f);
    for (int32_t y = 1; y < kHeight - 1; ++y) {
        for (int32_t x = 1; x < kWidth - 1; ++x) {
            const float* at = &luma[y * kWidth + x];
            sketch.edges[y * kWidth + x] = std::min(
                    std::hypot(at[1] - at[-1], at[kWidth] - at[-kWidth]), kMaxEdge);
        }
    }
    return sketch;
}

std::optional<ViewShift> MatchViews(const ViewSketch& a, const ViewSketch& b) {
    if (a.edges.empty() || b.edges.empty()) return std::nullopt;
    constexpr int32_t kColumns = 2 * kRangeX + 1;
    constexpr int32_t kRows = 2 * kRangeY + 1;
    std::array<double, static_cast<size_t>(kColumns) * kRows> correlation;
    for (int32_t dy = -kRangeY; dy <= kRangeY; ++dy) {
        for (int32_t dx = -kRangeX; dx <= kRangeX; ++dx) {
            correlation[(dy + kRangeY) * kColumns + dx + kRangeX] =
                    Correlation(a.edges, b.edges, dx, dy);
        }
    }
    const auto best = std::max_element(correlation.begin(), correlation.end());
    const int32_t index = static_cast<int32_t>(best - correlation.begin());
    const int32_t column = index % kColumns;
    const int32_t row = index / kColumns;
    if (*best < kMinCorrelation || column == 0 || column == kColumns - 1 || row == 0 ||
        row == kRows - 1) {
        return std::nullopt;
    }
    return ViewShift{(column - kRangeX + Peak(best[-1], best[0], best[1])) / kWidth,
                     (row - kRangeY + Peak(best[-kColumns], best[0], best[kColumns])) / kHeight};
}

}  // namespace aidl::android::hardware::camera::mainline
