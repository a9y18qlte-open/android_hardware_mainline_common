/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "MainlineCamera_Isp"

#include "isp/IspTuning.h"

#include <algorithm>
#include <cmath>
#include <sstream>

#include <android-base/file.h>
#include <android-base/logging.h>

namespace aidl::android::hardware::camera::mainline {

namespace {

template <typename T>
bool ReadValues(std::istringstream& in, size_t count, std::vector<T>* values) {
    values->clear();
    T value;
    while (in >> value) values->push_back(value);
    return values->size() == count;
}

}  // namespace

std::optional<double> GainModel::Factor(int32_t value, int32_t minimum) const {
    switch (kind) {
        case Kind::kLinear:
            if (minimum <= 0) return std::nullopt;
            return static_cast<double>(value) / minimum;
        case Kind::kSony:
            if (base <= 0 || value >= base || value < 0) return std::nullopt;
            return static_cast<double>(base) / (base - value);
    }
    return std::nullopt;
}

int32_t GainModel::Value(double factor, int32_t minimum) const {
    factor = std::max(factor, 1.0);
    switch (kind) {
        case Kind::kLinear:
            return static_cast<int32_t>(std::lround(factor * minimum));
        case Kind::kSony:
            return static_cast<int32_t>(std::lround(base - base / factor));
    }
    return minimum;
}

bool LensShading::Valid() const {
    if (columns < 2 || rows < 2) return false;
    const size_t size = static_cast<size_t>(columns) * rows;
    return std::all_of(gains.begin(), gains.end(), [&](const std::vector<float>& grid) {
        return grid.size() == size &&
               std::all_of(grid.begin(), grid.end(),
                           [](float gain) { return gain >= 0.25f && gain <= 16.0f; });
    });
}

bool BokehConfig::Valid() const {
    return !helper.empty() && helper[0] == '/' && !depth_camera.empty() && !cal_path.empty() &&
           cal_path[0] == '/' && cal_size > 0 && cal_size <= 65536 && fov > 0.0f && fov < 180.0f;
}

std::optional<IspTuning> ParseIspTuning(const std::string& text, const std::string& name) {
    IspTuning tuning;
    LensShading shading;
    bool has_shading = false;
    BokehConfig bokeh;
    bool has_bokeh = false;
    std::istringstream lines(text);
    std::string line;
    int number = 0;
    while (std::getline(lines, line)) {
        ++number;
        if (const size_t comment = line.find('#'); comment != std::string::npos) {
            line.erase(comment);
        }
        std::istringstream in(line);
        std::string key;
        if (!(in >> key)) continue;

        bool ok = true;
        std::vector<float> values;
        if (key == "black_level") {
            int value;
            ok = static_cast<bool>(in >> value) && value >= 0;
            if (ok) tuning.black_level = value;
        } else if (key == "gain_model") {
            std::string kind;
            in >> kind;
            if (kind == "linear") {
                tuning.gain_model = {};
            } else if (kind == "sony") {
                int base = 0;
                ok = static_cast<bool>(in >> base) && base > 0;
                if (ok) tuning.gain_model = {GainModel::Kind::kSony, base};
            } else {
                ok = false;
            }
        } else if (key == "ccm") {
            ok = ReadValues(in, 9, &values);
            if (ok) {
                std::array<float, 9> ccm;
                std::copy(values.begin(), values.end(), ccm.begin());
                tuning.ccm = ccm;
            }
        } else if (key == "lsc_grid") {
            ok = static_cast<bool>(in >> shading.columns >> shading.rows);
        } else if (key == "lsc_r" || key == "lsc_gr" || key == "lsc_gb" || key == "lsc_b") {
            const int index = key == "lsc_r" ? 0 : key == "lsc_gr" ? 1 : key == "lsc_gb" ? 2 : 3;
            ok = shading.columns > 0 && shading.rows > 0 &&
                 ReadValues(in, static_cast<size_t>(shading.columns) * shading.rows, &values);
            if (ok) {
                shading.gains[index] = values;
                has_shading = true;
            }
        } else if (key == "lsc_luma") {
            ok = static_cast<bool>(in >> tuning.lens_shading_luma);
            tuning.lens_shading_luma = std::clamp(tuning.lens_shading_luma, 0.0f, 1.0f);
        } else if (key == "saturation") {
            float value;
            ok = static_cast<bool>(in >> value) && value >= 0.0f;
            if (ok) tuning.saturation = value;
        } else if (key == "contrast") {
            ok = static_cast<bool>(in >> tuning.contrast);
            tuning.contrast = std::clamp(tuning.contrast, 0.0f, 1.0f);
        } else if (key == "sharpen") {
            ok = static_cast<bool>(in >> tuning.sharpen);
            int threshold;
            if (ok && in >> threshold) tuning.sharpen_threshold = std::max(threshold, 0);
            tuning.sharpen = std::clamp(tuning.sharpen, 0.0f, 4.0f);
        } else if (key == "luma_denoise") {
            ok = static_cast<bool>(in >> tuning.luma_denoise) && tuning.luma_denoise >= 0.0f;
            tuning.luma_denoise = std::clamp(tuning.luma_denoise, 0.0f, 64.0f);
        } else if (key == "chroma_denoise") {
            ok = static_cast<bool>(in >> tuning.chroma_denoise);
            tuning.chroma_denoise = std::clamp(tuning.chroma_denoise, 0, 8);
        } else if (key == "sensitivity") {
            ModeSensitivity mode;
            ok = static_cast<bool>(in >> mode.width >> mode.height >> mode.factor) &&
                 mode.width > 0 && mode.height > 0 && mode.factor > 0.0;
            if (ok) tuning.mode_sensitivity.push_back(mode);
        } else if (key == "af_range") {
            FocusRange range;
            ok = static_cast<bool>(in >> range.infinity >> range.macro) &&
                 range.infinity != range.macro;
            if (ok) tuning.focus_range = range;
        } else if (key == "af_settle") {
            double milliseconds = 0.0;
            ok = static_cast<bool>(in >> milliseconds) && milliseconds >= 0.0 &&
                 milliseconds <= 100.0;
            if (ok) tuning.focus_settle_ns = std::llround(milliseconds * 1'000'000);
        } else if (key == "lens") {
            LensOptics lens;
            ok = static_cast<bool>(in >> lens.focal_length >> lens.aperture >>
                                   lens.horizontal_fov) &&
                 lens.focal_length > 0.0f && lens.aperture > 0.0f && lens.horizontal_fov > 0.0f &&
                 lens.horizontal_fov < 180.0f;
            if (ok) tuning.lens = lens;
        } else if (key == "gyro_offset") {
            double milliseconds = 0.0;
            ok = static_cast<bool>(in >> milliseconds) && std::abs(milliseconds) <= 100.0;
            if (ok) tuning.gyro_offset_ns = std::llround(milliseconds * 1'000'000);
        } else if (key == "noise") {
            NoiseModel noise;
            ok = static_cast<bool>(in >> noise.shot >> noise.read) && noise.shot > 0.0 &&
                 noise.read >= 0.0;
            if (ok) tuning.noise = noise;
        } else if (key == "noise_grain") {
            ModeGrain mode;
            ok = static_cast<bool>(in >> mode.width >> mode.height >> mode.grain) &&
                 mode.width > 0 && mode.height > 0 && mode.grain >= 0.0f && mode.grain <= 1.0f;
            if (ok) tuning.mode_grain.push_back(mode);
        } else if (key == "magnification") {
            float factor = 0.0f;
            ok = static_cast<bool>(in >> factor) && factor > 0.0f;
            if (ok) tuning.magnification = factor;
        } else if (key == "flash_ratio") {
            double ratio = 0.0;
            ok = static_cast<bool>(in >> ratio) && ratio >= 1.0;
            if (ok) tuning.flash_ratio = ratio;
        } else if (key == "awb_locus") {
            std::vector<WhitePoint> locus;
            WhitePoint point;
            while (in >> point.red >> point.blue) locus.push_back(point);
            ok = in.eof() && locus.size() >= 2 &&
                 std::all_of(locus.begin(), locus.end(), [](const WhitePoint& point) {
                     return point.red > 0.0 && point.blue > 0.0;
                 });
            if (ok) {
                std::sort(locus.begin(), locus.end(),
                          [](const WhitePoint& a, const WhitePoint& b) { return a.red < b.red; });
                tuning.white_locus = std::move(locus);
            }
        } else if (key == "bokeh_helper") {
            ok = static_cast<bool>(in >> bokeh.helper) && !bokeh.helper.empty() &&
                 bokeh.helper[0] == '/';
            if (ok) has_bokeh = true;
        } else if (key == "bokeh_depth_camera") {
            ok = static_cast<bool>(in >> bokeh.depth_camera) && !bokeh.depth_camera.empty();
            if (ok) has_bokeh = true;
        } else if (key == "bokeh_cal_path") {
            ok = static_cast<bool>(in >> bokeh.cal_path) && !bokeh.cal_path.empty() &&
                 bokeh.cal_path[0] == '/';
            if (ok) has_bokeh = true;
        } else if (key == "bokeh_cal_offset") {
            ok = static_cast<bool>(in >> bokeh.cal_offset);
            if (ok) has_bokeh = true;
        } else if (key == "bokeh_cal_size") {
            ok = static_cast<bool>(in >> bokeh.cal_size) && bokeh.cal_size > 0 &&
                 bokeh.cal_size <= 65536;
            if (ok) has_bokeh = true;
        } else if (key == "bokeh_fov") {
            ok = static_cast<bool>(in >> bokeh.fov) && bokeh.fov > 0.0f && bokeh.fov < 180.0f;
            if (ok) has_bokeh = true;
        } else {
            LOG(WARNING) << name << ":" << number << ": unknown key " << key;
            continue;
        }
        if (!ok) LOG(WARNING) << name << ":" << number << ": malformed " << key;
    }

    if (has_shading) {
        if (shading.Valid()) {
            tuning.lens_shading = std::move(shading);
        } else {
            LOG(WARNING) << name << ": incomplete lens shading tables, ignored";
        }
    }
    if (has_bokeh) {
        if (bokeh.Valid()) {
            tuning.bokeh = std::move(bokeh);
        } else {
            LOG(WARNING) << name << ": incomplete bokeh config, ignored";
        }
    }
    return tuning;
}

double IspTuning::Sensitivity(int32_t width, int32_t height) const {
    for (const auto& mode : mode_sensitivity) {
        if (mode.width == width && mode.height == height) return mode.factor;
    }
    return 1.0;
}

float IspTuning::Grain(int32_t width, int32_t height) const {
    for (const auto& mode : mode_grain) {
        if (mode.width == width && mode.height == height) return mode.grain;
    }
    return 0.0f;
}

std::optional<IspTuning> LoadIspTuning(const std::string& path) {
    std::string text;
    if (!::android::base::ReadFileToString(path, &text)) {
        PLOG(ERROR) << "failed to read ISP tuning " << path;
        return std::nullopt;
    }
    return ParseIspTuning(text, path);
}

}  // namespace aidl::android::hardware::camera::mainline
