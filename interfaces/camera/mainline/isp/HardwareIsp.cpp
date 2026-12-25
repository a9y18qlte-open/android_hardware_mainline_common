/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#include "isp/HardwareIsp.h"

#include <time.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <iterator>
#include <vector>

#if defined(__aarch64__)
#include <arm_neon.h>
#endif

#include "isp/ToneMap.h"

namespace aidl::android::hardware::camera::mainline {

namespace {

constexpr int kGainOne = 128;
constexpr int kMaxGain = 4095;
constexpr int kShadingOne = 1024;
constexpr int kMaxShading = 8191;
constexpr int kGammaMax = 16383;
constexpr int kDefaultBlackLevel = 64;
constexpr double kWhiteLevel = 1023.0;
// The driver makes up for this mean of the two low bits.
constexpr float kLowBitsMean = 1.5f;
constexpr float kLowBitsWeight = 0.3f;
// Chroma corrections are in quarters of a level: all of it up to a luma of
// kShadowLuma, none 64 above that.
constexpr float kMaxCorrection = 124.0f;
constexpr float kMinCorrection = 2.0f;
constexpr int kShadowLuma = 64;
// Rows of chroma samples that share a correction.
constexpr int kCorrectionRows = 4;
constexpr size_t kHistory = 16;

template <typename T>
ControlValue Payload(uint32_t id, const std::vector<T>& values) {
    ControlValue control;
    control.id = id;
    control.payload.resize(values.size() * sizeof(T));
    std::memcpy(control.payload.data(), values.data(), control.payload.size());
    return control;
}

double Sample(const std::vector<double>& grid, int columns, int rows, double x, double y) {
    const int left = std::clamp(static_cast<int>(x), 0, std::max(columns - 2, 0));
    const int top = std::clamp(static_cast<int>(y), 0, std::max(rows - 2, 0));
    const int right = std::min(left + 1, columns - 1);
    const int bottom = std::min(top + 1, rows - 1);
    const double tx = x - left;
    const double ty = y - top;
    const auto at = [&](int column, int row) { return grid[row * columns + column]; };
    return (at(left, top) * (1 - tx) + at(right, top) * tx) * (1 - ty) +
           (at(left, bottom) * (1 - tx) + at(right, bottom) * tx) * ty;
}

std::vector<int32_t> ColorMatrix(const std::optional<std::array<float, 9>>& ccm) {
    std::vector<int32_t> matrix = {kGainOne, 0, 0, 0, kGainOne, 0, 0, 0, kGainOne};
    if (!ccm.has_value()) return matrix;
    for (int row = 0; row < 3; ++row) {
        double sum = 0.0;
        int32_t rounded = 0;
        for (int column = 0; column < 3; ++column) {
            const double value = (*ccm)[row * 3 + column] * kGainOne;
            sum += value;
            matrix[row * 3 + column] = static_cast<int32_t>(std::lround(value));
            rounded += matrix[row * 3 + column];
        }
        // Gray stays gray.
        matrix[row * 3 + row] += static_cast<int32_t>(std::lround(sum)) - rounded;
    }
    for (int32_t& value : matrix) value = std::clamp(value, -2048, 2047);
    return matrix;
}

// Adds `offsets` (quarters of a level) to a row of chroma samples where the
// luma of their 2x2 pixels is low.
void AddInShadows(const uint8_t* luma0, const uint8_t* luma1, const int16_t* u_offsets,
                  const int16_t* v_offsets, int width, uint8_t* u, uint8_t* v) {
    int x = 0;
#if defined(__aarch64__)
    const auto add = [](const int16_t* offsets, int16x8_t share, uint8_t* chroma) {
        const int16x8_t offset = vrshrq_n_s16(vmulq_s16(vld1q_s16(offsets), share), 9);
        const int16x8_t color = vreinterpretq_s16_u16(vmovl_u8(vld1_u8(chroma)));
        vst1_u8(chroma, vqmovun_s16(vaddq_s16(color, offset)));
    };
    for (; x + 8 <= width; x += 8) {
        const uint16x8_t sum = vpadalq_u8(vpaddlq_u8(vld1q_u8(luma0 + 2 * x)),
                                          vld1q_u8(luma1 + 2 * x));
        const uint8x8_t below = vqsub_u8(vdup_n_u8(kShadowLuma + 64), vrshrn_n_u16(sum, 2));
        if (vget_lane_u64(vreinterpret_u64_u8(below), 0) == 0) continue;
        const int16x8_t share = vreinterpretq_s16_u16(
                vmovl_u8(vmin_u8(vqadd_u8(below, below), vdup_n_u8(128))));
        add(u_offsets + x, share, u + x);
        add(v_offsets + x, share, v + x);
    }
#endif
    const auto add_one = [](int offset, int share, uint8_t* chroma) {
        *chroma = static_cast<uint8_t>(
                std::clamp(*chroma + ((offset * share + 256) >> 9), 0, 255));
    };
    for (; x < width; ++x) {
        const int luma =
                (luma0[2 * x] + luma0[2 * x + 1] + luma1[2 * x] + luma1[2 * x + 1] + 2) >> 2;
        const int share = std::clamp(2 * (kShadowLuma + 64 - luma), 0, 128);
        add_one(u_offsets[x], share, &u[x]);
        add_one(v_offsets[x], share, &v[x]);
    }
}

}  // namespace

bool HardwareIsp::IsSupported(ControlDevice* device) {
    return device->HasControl(kBlackLevel);
}

Size HardwareIsp::OutputSize(Size size) {
    return {size.width & ~15, size.height & ~3};
}

HardwareIsp::HardwareIsp(ControlDevice* device, const IspTuning& tuning)
    : device_(device), tuning_(tuning) {}

ControlValue HardwareIsp::WhiteBalance(const IspParams& params) const {
    std::vector<uint16_t> gains;
    for (const double gain : {params.red_gain * params.look.wb_scale[0], 1.0,
                              params.blue_gain * params.look.wb_scale[1]}) {
        const double value = gain * params.digital_gain / shading_scale_ * kGainOne;
        gains.push_back(static_cast<uint16_t>(std::clamp<long>(std::lround(value), 1, kMaxGain)));
    }
    return Payload(kWhiteBalance, gains);
}

void HardwareIsp::AddGamma(const IspLook& look, std::vector<ControlValue>* controls) {
    const double contrast = std::clamp(
            static_cast<double>(tuning_.contrast) + look.contrast_delta, 0.0, 1.0);
    gamma_.resize(kGammaPoints);
    for (int i = 0; i < kGammaPoints; ++i) {
        const double value = ToneCurve(static_cast<double>(i) / (kGammaPoints - 1), contrast,
                                       look.curves[1], curve_lift_);
        gamma_[i] = static_cast<uint16_t>(
                std::clamp<long>(std::lround(value * kGammaMax), 0, kGammaMax));
    }
    controls->push_back(Payload(kGamma, gamma_));
}

void HardwareIsp::AddLook(const IspLook& look, std::vector<ControlValue>* controls) {
    matrix_ = ColorMatrix(look.ccm.has_value() ? look.ccm : tuning_.ccm);
    controls->push_back(Payload(kColorMatrix, matrix_));
    low_bits_.clear();

    std::vector<uint16_t> shading(4 * kShadingColumns * kShadingRows, kShadingOne);
    shading_scale_ = 1.0;
    for (auto& grid : shading_) grid.clear();
    if (tuning_.lens_shading.has_value() && look.shading) {
        const LensShading& lsc = *tuning_.lens_shading;
        shading_ = ShadingGains(lsc, tuning_.lens_shading_luma);
        const auto& grids = shading_;
        double lowest = 1.0;
        for (const auto& grid : grids) {
            lowest = std::min(lowest, *std::min_element(grid.begin(), grid.end()));
        }
        shading_scale_ = 1.0 / std::max(lowest, 0.25);
        size_t i = 0;
        for (const auto& grid : grids) {
            for (int row = 0; row < kShadingRows; ++row) {
                for (int column = 0; column < kShadingColumns; ++column) {
                    const double gain =
                            Sample(grid, lsc.columns, lsc.rows,
                                   static_cast<double>(column) * (lsc.columns - 1) /
                                           (kShadingColumns - 1),
                                   static_cast<double>(row) * (lsc.rows - 1) / (kShadingRows - 1));
                    shading[i++] = static_cast<uint16_t>(std::clamp<long>(
                            std::lround(gain * shading_scale_ * kShadingOne), kShadingOne,
                            kMaxShading));
                }
            }
        }
    }
    controls->push_back(Payload(kLensShading, shading));
}

void HardwareIsp::Applied(const IspParams& params) {
    params_ = params;
    timespec now{};
    clock_gettime(CLOCK_MONOTONIC, &now);
    history_.emplace_back(now.tv_sec * 1'000'000'000LL + now.tv_nsec, params);
    if (history_.size() > kHistory) history_.pop_front();
}

const IspParams* HardwareIsp::ParamsAt(int64_t time_ns) const {
    const auto later = std::find_if(history_.begin(), history_.end(),
                                    [&](const auto& entry) { return entry.first > time_ns; });
    if (history_.empty()) return nullptr;
    return later == history_.begin() ? &later->second : &std::prev(later)->second;
}

bool HardwareIsp::Start(const IspParams& params) {
    std::vector<ControlValue> controls;
    controls.push_back({kBlackLevel, tuning_.black_level.value_or(kDefaultBlackLevel), {}});
    curve_lift_ = CurveLift(params.shadow_lift, params.analogue_gain, tuning_.noise);
    AddGamma(params.look, &controls);
    AddLook(params.look, &controls);

    const double saturation = std::clamp<double>(
            tuning_.saturation.value_or(tuning_.ccm.has_value() ? 1.0 : SoftIsp::kSaturation) *
                    params.look.saturation_scale,
            0.0, 4.0);
    saturation_ = saturation;
    controls.push_back({V4L2_CID_SATURATION,
                        static_cast<int32_t>(std::clamp<long>(std::lround(saturation * 128), 0,
                                                              511)),
                        {}});
    controls.push_back(WhiteBalance(params));

    params_.reset();
    history_.clear();
    if (!device_->SetControls(controls)) return false;
    Applied(params);
    return true;
}

bool SameHardwareLook(const IspLook& a, const IspLook& b) {
    return a.ccm == b.ccm && a.curves == b.curves && a.shading == b.shading;
}

bool HardwareIsp::Apply(const IspParams& params) {
    const bool same_look = params_.has_value() && SameHardwareLook(params_->look, params.look);
    const double lift = CurveLift(params.shadow_lift, params.analogue_gain, tuning_.noise);
    const bool same_gamma = same_look && lift == curve_lift_ &&
                            params_->look.contrast_delta == params.look.contrast_delta;
    const double saturation = std::clamp<double>(
            tuning_.saturation.value_or(tuning_.ccm.has_value() ? 1.0 : SoftIsp::kSaturation) *
                    params.look.saturation_scale,
            0.0, 4.0);
    const bool same_saturation = std::abs(saturation - saturation_) < 1e-4;
    if (same_gamma && same_saturation && params_->red_gain == params.red_gain &&
        params_->blue_gain == params.blue_gain && params_->digital_gain == params.digital_gain &&
        params_->look.wb_scale == params.look.wb_scale) {
        return true;
    }
    std::vector<ControlValue> controls;
    curve_lift_ = lift;
    if (!same_gamma) AddGamma(params.look, &controls);
    if (!same_look) AddLook(params.look, &controls);
    if (!same_saturation) {
        saturation_ = saturation;
        controls.push_back({V4L2_CID_SATURATION,
                            static_cast<int32_t>(std::clamp<long>(std::lround(saturation * 128), 0,
                                                                  511)),
                            {}});
    }
    controls.push_back(WhiteBalance(params));
    if (!device_->SetControls(controls)) {
        if (!same_gamma || !same_saturation) params_.reset();
        return false;
    }
    Applied(params);
    return true;
}

void HardwareIsp::CorrectShadows(const LowBitStats& stats, I420Image* image, bool measured) {
    const int width = image->width() / 2;
    const int height = image->height() / 2;
    if (!params_.has_value() || stats.columns < 2 || stats.rows < 2 || width < 1 || height < 1) {
        return;
    }
    const size_t bands = static_cast<size_t>((height + kCorrectionRows - 1) / kCorrectionRows);
    if (measured || bands_.size() != bands ||
        bands_.front().offsets[0].size() != static_cast<size_t>(width)) {
        UpdateCorrection(stats, *image);
    }
    for (int y = 0; y < height; ++y) {
        const CorrectionBand& band = bands_[y / kCorrectionRows];
        if (!band.needed) continue;
        const uint8_t* luma = image->y() + static_cast<size_t>(2 * y) * image->y_stride();
        const size_t chroma_row = static_cast<size_t>(y) * image->uv_stride();
        AddInShadows(luma, luma + image->y_stride(), band.offsets[0].data(),
                     band.offsets[1].data(), width, image->u() + chroma_row,
                     image->v() + chroma_row);
    }
}

void HardwareIsp::UpdateCorrection(const LowBitStats& stats, const I420Image& image) {
    const int columns = stats.columns;
    const int rows = stats.rows;
    const int width = image.width() / 2;
    const int height = image.height() / 2;

    const size_t cells = static_cast<size_t>(columns) * rows;
    const bool first = low_bits_.size() != cells;
    if (first) {
        low_bits_.assign(cells, {});
        cell_shading_.assign(cells, {1.0f, 1.0f, 1.0f});
        if (tuning_.lens_shading.has_value() && !shading_[0].empty()) {
            const LensShading& lsc = *tuning_.lens_shading;
            for (size_t cell = 0; cell < cells; ++cell) {
                const double x = (cell % columns + 0.5) * (lsc.columns - 1) / columns;
                const double y = (cell / columns + 0.5) * (lsc.rows - 1) / rows;
                for (int color = 0; color < 3; ++color) {
                    cell_shading_[cell][color] = static_cast<float>(
                            Sample(shading_[color == 0 ? 0 : color == 1 ? 1 : 3], lsc.columns,
                                   lsc.rows, x, y));
                }
            }
        }
    }
    for (int row = 0; row < rows; ++row) {
        const int above = std::max(row - 1, 0) * columns;
        const int below = std::min(row + 1, rows - 1) * columns;
        for (int column = 0; column < columns; ++column) {
            const size_t cell = static_cast<size_t>(row) * columns + column;
            for (int color = 0; color < 3; ++color) {
                const float mean = (stats.low_bits[above + column][color] +
                                    2 * stats.low_bits[cell][color] +
                                    stats.low_bits[below + column][color]) / 4 - kLowBitsMean;
                float& average = low_bits_[cell][color];
                average = first ? mean : average + (mean - average) * kLowBitsWeight;
            }
        }
    }

    // What the ISP makes of a colour, as chroma in quarters of a level.
    const double black = tuning_.black_level.value_or(kDefaultBlackLevel);
    const double range = image.full_range ? 255.0 : 224.0;
    const auto chroma = [&](const std::array<double, 3>& linear) {
        double rgb[3];
        for (int i = 0; i < 3; ++i) {
            const double value = (matrix_[i * 3] * linear[0] + matrix_[i * 3 + 1] * linear[1] +
                                  matrix_[i * 3 + 2] * linear[2]) / kGainOne;
            const double x = std::clamp(value, 0.0, 1.0) * (kGammaPoints - 1);
            const int point = std::min(static_cast<int>(x), kGammaPoints - 2);
            rgb[i] = (gamma_[point] + (gamma_[point + 1] - gamma_[point]) * (x - point)) /
                     kGammaMax;
        }
        const double luma = 0.299 * rgb[0] + 0.587 * rgb[1] + 0.114 * rgb[2];
        const double scale = 4 * range * saturation_;
        return std::array<double, 2>{(rgb[2] - luma) * 0.564 * scale,
                                     (rgb[0] - luma) * 0.713 * scale};
    };
    const std::array<double, 3> gains = {
            params_->red_gain * params_->look.wb_scale[0] * params_->digital_gain,
            params_->digital_gain,
            params_->blue_gain * params_->look.wb_scale[1] * params_->digital_gain};
    std::vector<float> correction[2];
    for (auto& plane : correction) plane.resize(cells);
    std::vector<float> row_largest(rows, 0.0f);
    for (int row = 0; row < rows; ++row) {
        for (int column = 0; column < columns; ++column) {
            const size_t cell = static_cast<size_t>(row) * columns + column;
            std::array<double, 3> exact, seen;
            for (int color = 0; color < 3; ++color) {
                const double gain =
                        gains[color] * cell_shading_[cell][color] / (kWhiteLevel - black);
                const double sample = stats.sample[cell][color] - black;
                exact[color] = std::clamp(sample * gain, 0.0, 1.0);
                seen[color] = std::clamp((sample - low_bits_[cell][color]) * gain, 0.0, 1.0);
            }
            const auto wanted = chroma(exact);
            const auto made = chroma(seen);
            for (int i = 0; i < 2; ++i) {
                const float value = std::clamp(static_cast<float>(wanted[i] - made[i]),
                                               -kMaxCorrection, kMaxCorrection);
                correction[i][cell] = value;
                row_largest[row] = std::max(row_largest[row], std::abs(value));
            }
        }
    }

    // Positions on the grid of the columns of the image.
    std::vector<int> left(width);
    std::vector<float> share(width);
    const double column_step = static_cast<double>(columns) / width;
    for (int x = 0; x < width; ++x) {
        const double position = std::clamp((x + 0.5) * column_step - 0.5, 0.0, columns - 1.0);
        left[x] = std::min(static_cast<int>(position), columns - 2);
        share[x] = static_cast<float>(position - left[x]);
    }
    // The statistics are those of the first two rows of each cell.
    const double row_step = static_cast<double>(rows) / height;
    const double row_offset = 1.0 / stats.row_height;
    std::vector<float> line(columns);
    bands_.resize(static_cast<size_t>((height + kCorrectionRows - 1) / kCorrectionRows));
    for (size_t index = 0; index < bands_.size(); ++index) {
        CorrectionBand& band = bands_[index];
        for (auto& plane : band.offsets) plane.resize(width);
        const double position =
                std::clamp((static_cast<int>(index) * kCorrectionRows + kCorrectionRows / 2.0) *
                                           row_step -
                                   row_offset,
                           0.0, rows - 1.0);
        const int top = std::min(static_cast<int>(position), rows - 2);
        const float lower = static_cast<float>(position - top);
        const size_t first_cell = static_cast<size_t>(top) * columns;
        band.needed = std::any_of(&row_largest[top], &row_largest[top] + 2,
                                  [](float value) { return value >= kMinCorrection; });
        if (!band.needed) continue;
        for (int i = 0; i < 2; ++i) {
            const float* cell = &correction[i][first_cell];
            for (int column = 0; column < columns; ++column) {
                line[column] = cell[column] + (cell[column + columns] - cell[column]) * lower;
            }
            for (int x = 0; x < width; ++x) {
                const float value = line[left[x]] + (line[left[x] + 1] - line[left[x]]) * share[x];
                band.offsets[i][x] = static_cast<int16_t>(value);
            }
        }
    }
}

}  // namespace aidl::android::hardware::camera::mainline
