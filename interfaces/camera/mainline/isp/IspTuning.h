/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace aidl::android::hardware::camera::mainline {

// How a sensor's analogue gain control maps to a gain factor.
struct GainModel {
    enum class Kind {
        // factor = value / minimum (the minimum is 1x).
        kLinear,
        // factor = base / (base - value), as on Sony sensors (value 0 is 1x).
        kSony,
    };
    Kind kind = Kind::kLinear;
    int32_t base = 0;

    // Gain factor of a control value, nullopt when the model does not apply
    // to the control's range.
    std::optional<double> Factor(int32_t value, int32_t minimum) const;
    // Control value closest to `factor`, not checked against the range.
    int32_t Value(double factor, int32_t minimum) const;
};

// Lens shading correction: gains on a grid spanning the full frame, per Bayer
// colour (BayerColor order: red, green in red rows, green in blue rows, blue).
struct LensShading {
    int32_t columns = 0;
    int32_t rows = 0;
    std::array<std::vector<float>, 4> gains;

    bool Valid() const;
};

// Sensitivity of a sensor mode relative to the one at 1x, e.g. of a binned
// mode that sums pixels.
struct ModeSensitivity {
    int32_t width = 0;
    int32_t height = 0;
    double factor = 1.0;
};

// How coarse the noise of a sensor mode is: 0 when that of its samples is
// independent, 1 for a mode that makes a Bayer mosaic of a quad Bayer one.
struct ModeGrain {
    int32_t width = 0;
    int32_t height = 0;
    float grain = 0.0f;
};

// Raw R/G and B/G of gray under a light source.
struct WhitePoint {
    double red = 0.0;
    double blue = 0.0;
};

// Lens positions (V4L2_CID_FOCUS_ABSOLUTE) of a camera module's voice coil
// lens: focused at infinity and at the minimum focus distance.
struct FocusRange {
    int32_t infinity = 0;
    int32_t macro = 0;
};

struct LensOptics {
    float focal_length = 0.0f;
    float aperture = 0.0f;
    float horizontal_fov = 0.0f;
};

// Noise of the raw samples, as the variance of a sample x (0-1, black level
// removed): shot * gain * x + read * gain^2, with the gain of the sensor.
struct NoiseModel {
    double shot = 1.7e-4;
    double read = 1e-7;
};

// Dual-camera bokeh configuration from a tuning file.
struct BokehConfig {
    std::string helper;
    // Sensor model/entity selector or numeric camera ID of the depth camera.
    std::string depth_camera;
    std::string cal_path;
    uint64_t cal_offset = 0;
    uint32_t cal_size = 0;
    float fov = 0.0f;

    bool Valid() const;
};

// Tuning of the software ISP for one camera module. Everything is optional;
// unset values keep the generic behaviour.
struct IspTuning {
    // In the sensor's bit depth.
    std::optional<int> black_level;
    GainModel gain_model;
    // Row major, applied to linear camera RGB after white balance.
    std::optional<std::array<float, 9>> ccm;
    std::optional<LensShading> lens_shading;
    // Share of the luminance shading that is corrected (0-1); the colour
    // shading is always corrected fully.
    float lens_shading_luma = 1.0f;
    // Chroma gain after conversion to YCbCr. Without a colour correction
    // matrix the default makes up for the missing saturation.
    std::optional<float> saturation;
    // Contrast of the tone curve: 0 is plain sRGB.
    float contrast = 0.0f;
    // Unsharp mask on luma: amount (0 = off) and the difference below which
    // nothing is sharpened (8 bit levels).
    float sharpen = 0.0f;
    int32_t sharpen_threshold = 2;
    // Edge preserving luma denoise: neighbours closer than this many 8 bit
    // levels at 1x gain in half resolution count, scaled by the square root
    // of the total gain (0 = off).
    float luma_denoise = 0.0f;
    // Radius of the chroma denoise filter, in chroma samples (0 = off).
    int32_t chroma_denoise = 0;
    std::vector<ModeSensitivity> mode_sensitivity;
    std::optional<FocusRange> focus_range;
    // Time the lens takes to settle after a move.
    std::optional<int64_t> focus_settle_ns;
    std::optional<LensOptics> lens;
    // For video stabilisation: what to add to the time a frame was read out to
    // get the time at which the gyroscope reports how the camera moved then.
    std::optional<int64_t> gyro_offset_ns;
    // How much larger than with the main lens of a logical multi-camera things
    // are in the middle of the image. The horizontal fields of view tell that
    // as long as neither lens is distorted.
    std::optional<float> magnification;
    // Gray under the usual light sources, by increasing R/G (from daylight
    // to incandescent): where white balance looks for neutral areas.
    std::vector<WhitePoint> white_locus;
    NoiseModel noise;
    std::vector<ModeGrain> mode_grain;
    // Light of the flash at its flash current, relative to torch brightness.
    double flash_ratio = 4.0;
    std::optional<BokehConfig> bokeh;

    // Sensitivity of the mode of that size, 1 when not listed.
    double Sensitivity(int32_t width, int32_t height) const;
    // Coarseness of the noise of that mode, 0 when not listed.
    float Grain(int32_t width, int32_t height) const;
};

// Reads a tuning file: one "key values..." line per setting, '#' comments.
//   black_level <n>
//   gain_model linear | sony <base>
//   ccm <9 numbers>
//   lsc_grid <columns> <rows>
//   lsc_r | lsc_gr | lsc_gb | lsc_b <columns x rows numbers>
//   lsc_luma <0-1>
//   saturation <n>   contrast <n>   sharpen <amount> [threshold]
//   chroma_denoise <radius>   luma_denoise <levels>
//   sensitivity <width> <height> <factor>   (one line per mode)
//   af_range <infinity> <macro>   (lens positions)
//   af_settle <milliseconds>
//   lens <focal_mm> <aperture> <hfov_deg>
//   gyro_offset <milliseconds>   (lets the camera stabilise video, needs lens)
//   magnification <factor>   (relative to the main lens)
//   noise <shot> <read>
//   noise_grain <width> <height> <0-1>   (one line per mode with coarse noise)
//   flash_ratio <factor>   (light of the flash over that of the torch)
//   awb_locus <r/g> <b/g> [<r/g> <b/g>...]   (gray under 2+ light sources)
//   bokeh_helper <path>
//   bokeh_depth_camera <selector-or-id>
//   bokeh_cal_path <path>
//   bokeh_cal_offset <bytes>
//   bokeh_cal_size <bytes>
//   bokeh_fov <degrees>
// Unknown keys and malformed lines are logged and skipped.
std::optional<IspTuning> LoadIspTuning(const std::string& path);
std::optional<IspTuning> ParseIspTuning(const std::string& text, const std::string& name);

}  // namespace aidl::android::hardware::camera::mainline
