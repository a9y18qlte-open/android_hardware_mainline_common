/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#include "session/RequestSettings.h"

#include <algorithm>
#include <cmath>
#include <functional>

#include <system/camera_metadata.h>

#include "device/RequestTemplates.h"

namespace aidl::android::hardware::camera::mainline {

namespace {

// Zoom ratios this close to 1 are no zoom.
constexpr float kZoomEpsilon = 1e-4f;

// Share of the field of view's width and height the default AF window
// covers.
constexpr int32_t kAfWindowPercent = 40;

Rect Centered(Size array, int32_t width, int32_t height) {
    return {(array.width - width) / 2, (array.height - height) / 2, width, height};
}

std::optional<Rect> ParseRegion(const Metadata& settings, uint32_t tag, Size array) {
    const auto regions = settings.GetI32s(tag);
    for (size_t i = 0; i + 5 <= regions.size(); i += 5) {
        const int32_t left = std::clamp(regions[i], 0, array.width);
        const int32_t top = std::clamp(regions[i + 1], 0, array.height);
        const int32_t right = std::clamp(regions[i + 2], 0, array.width);
        const int32_t bottom = std::clamp(regions[i + 3], 0, array.height);
        if (regions[i + 4] > 0 && right > left && bottom > top) {
            return Rect{left, top, right - left, bottom - top};
        }
    }
    return std::nullopt;
}

// With a zoom ratio, regions are relative to what the output shows, as if that
// was the array.
Rect Within(const Rect& field, const Rect& region, Size array) {
    const auto scale = [](int32_t value, int32_t to, int32_t from) {
        return static_cast<int32_t>(static_cast<int64_t>(value) * to / from);
    };
    return {field.x + scale(region.x, field.width, array.width),
            field.y + scale(region.y, field.height, array.height),
            std::max(1, scale(region.width, field.width, array.width)),
            std::max(1, scale(region.height, field.height, array.height))};
}

// The first AF region with a weight, clamped to the array; the middle of
// `field` if there is none.
Rect AfRegion(const Metadata& settings, Size array, const Rect& field, bool zoomed) {
    if (auto region = ParseRegion(settings, ANDROID_CONTROL_AF_REGIONS, array)) {
        return zoomed ? Within(field, *region, array) : *region;
    }
    const int32_t width = field.width * kAfWindowPercent / 100;
    const int32_t height = field.height * kAfWindowPercent / 100;
    return {field.x + (field.width - width) / 2, field.y + (field.height - height) / 2, width,
            height};
}

// A mode of the settings, `fallback` when missing or not offered.
uint8_t Mode(const Metadata& settings, uint32_t tag, const Metadata& characteristics,
             uint32_t available_tag, uint8_t fallback) {
    const auto mode = settings.GetU8(tag);
    const auto available = characteristics.Find(available_tag);
    if (!mode.has_value() || !available.has_value()) return fallback;
    const uint8_t* end = available->data.u8 + available->count;
    return std::find(available->data.u8, end, *mode) != end ? *mode : fallback;
}

std::vector<float> ParseCurve(const Metadata& settings, uint32_t tag) {
    std::vector<float> curve = settings.GetFloats(tag);
    if (curve.size() < 4 || curve.size() % 2 != 0 ||
        curve.size() > 2 * CameraDescription::kMaxCurvePoints) {
        return {};
    }
    for (float& value : curve) {
        if (!std::isfinite(value)) return {};
        value = std::clamp(value, 0.0f, 1.0f);
    }
    for (size_t i = 2; i < curve.size(); i += 2) {
        if (curve[i] <= curve[i - 2]) return {};
    }
    return curve;
}

std::array<std::vector<float>, 3> ParseCurves(const Metadata& settings, uint8_t mode) {
    std::array<std::vector<float>, 3> curves;
    if (mode == ANDROID_TONEMAP_MODE_CONTRAST_CURVE) {
        curves = {ParseCurve(settings, ANDROID_TONEMAP_CURVE_RED),
                  ParseCurve(settings, ANDROID_TONEMAP_CURVE_GREEN),
                  ParseCurve(settings, ANDROID_TONEMAP_CURVE_BLUE)};
        for (const auto& curve : curves) {
            if (curve.empty()) return {};
        }
    } else if (mode == ANDROID_TONEMAP_MODE_GAMMA_VALUE) {
        const float gamma =
                std::clamp(settings.GetFloat(ANDROID_TONEMAP_GAMMA).value_or(2.2f), 1.0f, 5.0f);
        curves.fill(SampleToneCurve([&](double linear) { return std::pow(linear, 1.0 / gamma); }));
    } else if (mode == ANDROID_TONEMAP_MODE_PRESET_CURVE) {
        const bool rec709 = settings.GetU8(ANDROID_TONEMAP_PRESET_CURVE) ==
                            ANDROID_TONEMAP_PRESET_CURVE_REC709;
        curves.fill(SampleToneCurve([&](double linear) {
            if (!rec709) return ToneCurve(linear, 0.0);
            return linear < 0.018 ? 4.5 * linear : 1.099 * std::pow(linear, 0.45) - 0.099;
        }));
    }
    return curves;
}

// Every colour of the image becomes a shade of `tint`.
std::array<float, 9> Tinted(const std::array<float, 9>& ccm, const std::array<float, 3>& tint) {
    std::array<float, 9> tinted;
    for (size_t column = 0; column < 3; ++column) {
        const float luma =
                0.299f * ccm[column] + 0.587f * ccm[3 + column] + 0.114f * ccm[6 + column];
        for (size_t row = 0; row < 3; ++row) tinted[3 * row + column] = tint[row] * luma;
    }
    return tinted;
}

void ApplyEffect(uint8_t effect, const CameraDescription::PostProcessing& defaults,
                 IspLook* look) {
    const auto tint = [&](const std::array<float, 3>& color) {
        look->ccm = Tinted(look->ccm.value_or(defaults.ccm), color);
    };
    const auto map = [&](const std::function<float(float)>& level) {
        for (auto& curve : look->curves) {
            if (curve.empty()) curve = defaults.tone_curve;
            for (size_t i = 1; i < curve.size(); i += 2) curve[i] = level(curve[i]);
        }
    };
    switch (effect) {
        case ANDROID_CONTROL_EFFECT_MODE_MONO:
            tint({1.0f, 1.0f, 1.0f});
            break;
        case ANDROID_CONTROL_EFFECT_MODE_SEPIA:
            tint({1.25f, 0.95f, 0.6f});
            break;
        case ANDROID_CONTROL_EFFECT_MODE_AQUA:
            tint({0.55f, 1.05f, 1.3f});
            break;
        case ANDROID_CONTROL_EFFECT_MODE_NEGATIVE:
            map([](float level) { return 1.0f - level; });
            break;
        case ANDROID_CONTROL_EFFECT_MODE_SOLARIZE:
            map([](float level) { return level < 0.5f ? level : 1.0f - level; });
            break;
        case ANDROID_CONTROL_EFFECT_MODE_POSTERIZE:
            map([](float level) { return std::min(std::floor(level * 5.0f), 4.0f) / 4.0f; });
            break;
        default:
            break;
    }
}

void ParsePostProcessing(const Metadata& settings, const CameraDescription& description,
                         RequestSettings* parsed) {
    const Metadata& m = description.characteristics();
    const auto off = [&](uint32_t tag, uint32_t available_tag) {
        // OFF is 0 for all of them.
        return Mode(settings, tag, m, available_tag, 1) == 0;
    };
    IspLook& look = parsed->look;
    const uint8_t hot_pixel = Mode(settings, ANDROID_HOT_PIXEL_MODE, m,
                                   ANDROID_HOT_PIXEL_AVAILABLE_HOT_PIXEL_MODES,
                                   ANDROID_HOT_PIXEL_MODE_FAST);
    look.hot_pixel = hot_pixel == ANDROID_HOT_PIXEL_MODE_HIGH_QUALITY
                             ? IspLook::HotPixelMode::kHighQuality
                     : hot_pixel == ANDROID_HOT_PIXEL_MODE_FAST
                             ? IspLook::HotPixelMode::kFast
                             : IspLook::HotPixelMode::kOff;
    look.sharpen = !off(ANDROID_EDGE_MODE, ANDROID_EDGE_AVAILABLE_EDGE_MODES);
    look.denoise = !off(ANDROID_NOISE_REDUCTION_MODE,
                        ANDROID_NOISE_REDUCTION_AVAILABLE_NOISE_REDUCTION_MODES);
    parsed->high_quality_still =
            settings.GetU8(ANDROID_CONTROL_CAPTURE_INTENT) ==
                    ANDROID_CONTROL_CAPTURE_INTENT_STILL_CAPTURE &&
            (settings.GetU8(ANDROID_NOISE_REDUCTION_MODE) ==
                     ANDROID_NOISE_REDUCTION_MODE_HIGH_QUALITY ||
             settings.GetU8(ANDROID_EDGE_MODE) == ANDROID_EDGE_MODE_HIGH_QUALITY ||
             hot_pixel == ANDROID_HOT_PIXEL_MODE_HIGH_QUALITY);
    look.shading = !off(ANDROID_SHADING_MODE, ANDROID_SHADING_AVAILABLE_MODES);
    look.curves = ParseCurves(settings, Mode(settings, ANDROID_TONEMAP_MODE, m,
                                             ANDROID_TONEMAP_AVAILABLE_TONE_MAP_MODES,
                                             ANDROID_TONEMAP_MODE_FAST));

    if (parsed->awb_mode != ANDROID_CONTROL_AWB_MODE_OFF ||
        settings.GetU8(ANDROID_COLOR_CORRECTION_MODE) !=
                ANDROID_COLOR_CORRECTION_MODE_TRANSFORM_MATRIX) {
        return;
    }
    const auto gains = settings.GetFloats(ANDROID_COLOR_CORRECTION_GAINS);
    if (gains.size() == 4) {
        const double green = (gains[1] + gains[2]) / 2.0;
        if (green > 0.0) parsed->white_balance = {gains[0] / green, gains[3] / green};
    }
    const auto transform = settings.GetRationals(ANDROID_COLOR_CORRECTION_TRANSFORM);
    if (transform.size() == 9) {
        look.ccm.emplace();
        std::transform(transform.begin(), transform.end(), look.ccm->begin(), [](float value) {
            return std::clamp(value, -IspLook::kMaxCcm, IspLook::kMaxCcm);
        });
    }
}

}  // namespace

Metadata HighSpeedSettings(const Metadata& settings, const CameraDescription& description) {
    Metadata result = settings;
    result.SetU8(ANDROID_CONTROL_MODE, ANDROID_CONTROL_MODE_AUTO);
    result.SetU8(ANDROID_STATISTICS_FACE_DETECT_MODE, ANDROID_STATISTICS_FACE_DETECT_MODE_OFF);
    result.SetU8(ANDROID_CONTROL_AE_MODE, ANDROID_CONTROL_AE_MODE_ON);
    result.SetU8(ANDROID_CONTROL_AWB_MODE, ANDROID_CONTROL_AWB_MODE_AUTO);
    if (description.has_lens()) {
        result.SetU8(ANDROID_CONTROL_AF_MODE, ANDROID_CONTROL_AF_MODE_CONTINUOUS_VIDEO);
    }
    if (description.post_processing().has_value()) {
        result.SetU8(ANDROID_COLOR_CORRECTION_MODE, ANDROID_COLOR_CORRECTION_MODE_FAST);
        result.SetU8(ANDROID_EDGE_MODE, ANDROID_EDGE_MODE_FAST);
        result.SetU8(ANDROID_HOT_PIXEL_MODE, ANDROID_HOT_PIXEL_MODE_FAST);
        result.SetU8(ANDROID_NOISE_REDUCTION_MODE, ANDROID_NOISE_REDUCTION_MODE_FAST);
        result.SetU8(ANDROID_SHADING_MODE, ANDROID_SHADING_MODE_FAST);
        result.SetU8(ANDROID_TONEMAP_MODE, ANDROID_TONEMAP_MODE_FAST);
    }
    return result;
}

RequestSettings ParseSettings(const Metadata& settings, const CameraDescription& description,
                              const std::vector<HighSpeedOutput>& high_speed) {
    RequestSettings parsed;

    const auto fps = settings.GetI32s(ANDROID_CONTROL_AE_TARGET_FPS_RANGE);
    const auto& ranges = description.fps_ranges();
    if (!high_speed.empty()) {
        // By default the preview of the lowest rate.
        parsed.fps_range = {kHighSpeedPreviewRate, high_speed.front().frame_rate};
        for (const auto& output : high_speed) {
            if (fps.size() == 2 && fps[1] == output.frame_rate &&
                (fps[0] == fps[1] || fps[0] == kHighSpeedPreviewRate)) {
                parsed.fps_range = {fps[0], fps[1]};
            }
        }
        if (parsed.fps_range[0] != parsed.fps_range[1]) {
            parsed.frame_step = parsed.fps_range[1] / kHighSpeedPreviewRate;
        }
    } else if (fps.size() == 2 && std::find(ranges.begin(), ranges.end(),
                                     std::array<int32_t, 2>{fps[0], fps[1]}) != ranges.end()) {
        parsed.fps_range = {fps[0], fps[1]};
    } else {
        parsed.fps_range = DefaultFpsRange(description, /*fixed=*/false);
    }
    // The preview of a high speed session looks like the video.
    parsed.min_frame_rate = high_speed.empty() ? parsed.fps_range[0] : parsed.fps_range[1];

    const auto ev_range = description.ae_compensation_range();
    parsed.ae_compensation =
            std::clamp(settings.GetI32(ANDROID_CONTROL_AE_EXPOSURE_COMPENSATION).value_or(0),
                       ev_range[0], ev_range[1]);
    if (const auto range = description.exposure_time_range()) {
        if (const auto exposure = settings.GetI64(ANDROID_SENSOR_EXPOSURE_TIME)) {
            parsed.exposure_time_ns = std::clamp(*exposure, (*range)[0], (*range)[1]);
        }
    }
    if (const auto range = description.sensitivity_range()) {
        if (const auto sensitivity = settings.GetI32(ANDROID_SENSOR_SENSITIVITY)) {
            parsed.sensitivity = std::clamp(*sensitivity, (*range)[0], (*range)[1]);
        }
    }
    if (description.has_isp()) {
        const auto boost_range = description.post_raw_boost_range();
        parsed.post_raw_sensitivity_boost = std::clamp(
                settings.GetI32(ANDROID_CONTROL_POST_RAW_SENSITIVITY_BOOST).value_or(100),
                boost_range[0], boost_range[1]);
    }
    const auto antibanding_modes = description.antibanding_modes();
    parsed.antibanding_mode = settings.GetU8(ANDROID_CONTROL_AE_ANTIBANDING_MODE)
                                      .value_or(ANDROID_CONTROL_AE_ANTIBANDING_MODE_AUTO);
    if (std::find(antibanding_modes.begin(), antibanding_modes.end(), parsed.antibanding_mode) ==
        antibanding_modes.end()) {
        parsed.antibanding_mode = ANDROID_CONTROL_AE_ANTIBANDING_MODE_AUTO;
    }
    switch (parsed.antibanding_mode) {
        case ANDROID_CONTROL_AE_ANTIBANDING_MODE_OFF:
            parsed.mains_hz = 0;
            break;
        case ANDROID_CONTROL_AE_ANTIBANDING_MODE_50HZ:
            parsed.mains_hz = 50;
            break;
        case ANDROID_CONTROL_AE_ANTIBANDING_MODE_60HZ:
            parsed.mains_hz = 60;
            break;
        default:
            parsed.mains_hz = description.candidate().mains_hz;
            break;
    }
    parsed.ae_lock = settings.GetU8(ANDROID_CONTROL_AE_LOCK) == ANDROID_CONTROL_AE_LOCK_ON;
    parsed.awb_lock = settings.GetU8(ANDROID_CONTROL_AWB_LOCK) == ANDROID_CONTROL_AWB_LOCK_ON;
    const uint8_t requested_awb =
            settings.GetU8(ANDROID_CONTROL_AWB_MODE).value_or(ANDROID_CONTROL_AWB_MODE_AUTO);
    const auto& awb_modes = description.awb_modes();
    parsed.awb_mode =
            std::find(awb_modes.begin(), awb_modes.end(), requested_awb) != awb_modes.end()
                    ? requested_awb
                    : ANDROID_CONTROL_AWB_MODE_AUTO;

    const uint8_t requested_ae =
            settings.GetU8(ANDROID_CONTROL_AE_MODE).value_or(ANDROID_CONTROL_AE_MODE_ON);
    const auto& ae_modes = description.ae_modes();
    parsed.ae_mode = std::find(ae_modes.begin(), ae_modes.end(), requested_ae) != ae_modes.end()
                             ? requested_ae
                             : ANDROID_CONTROL_AE_MODE_ON;
    const uint8_t control_mode =
            Mode(settings, ANDROID_CONTROL_MODE, description.characteristics(),
                 ANDROID_CONTROL_AVAILABLE_MODES, ANDROID_CONTROL_MODE_AUTO);
    const bool automatic = control_mode != ANDROID_CONTROL_MODE_OFF;
    if (!automatic) {
        parsed.ae_mode = ANDROID_CONTROL_AE_MODE_OFF;
        parsed.awb_mode = ANDROID_CONTROL_AWB_MODE_OFF;
    }
    if (description.has_manual_exposure() && parsed.ae_mode == ANDROID_CONTROL_AE_MODE_OFF) {
        const int64_t longest = description.characteristics()
                                        .GetI64(ANDROID_SENSOR_INFO_MAX_FRAME_DURATION)
                                        .value_or(0);
        if (const auto duration = settings.GetI64(ANDROID_SENSOR_FRAME_DURATION)) {
            parsed.frame_duration_ns = std::clamp<int64_t>(*duration, 0, longest);
        }
    }
    parsed.flash_mode = settings.GetU8(ANDROID_FLASH_MODE).value_or(ANDROID_FLASH_MODE_OFF);
    parsed.precapture_trigger = settings.GetU8(ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER)
                                        .value_or(ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER_IDLE);
    parsed.still_capture = settings.GetU8(ANDROID_CONTROL_CAPTURE_INTENT) ==
                           ANDROID_CONTROL_CAPTURE_INTENT_STILL_CAPTURE;

    parsed.af_mode = settings.GetU8(ANDROID_CONTROL_AF_MODE).value_or(ANDROID_CONTROL_AF_MODE_OFF);
    if (!automatic) parsed.af_mode = ANDROID_CONTROL_AF_MODE_OFF;
    parsed.af_trigger = settings.GetU8(ANDROID_CONTROL_AF_TRIGGER)
                                .value_or(ANDROID_CONTROL_AF_TRIGGER_IDLE);
    parsed.focus_distance = std::max(settings.GetFloat(ANDROID_LENS_FOCUS_DISTANCE).value_or(0.0f),
                                     0.0f);

    parsed.face_detection =
            Mode(settings, ANDROID_STATISTICS_FACE_DETECT_MODE, description.characteristics(),
                 ANDROID_STATISTICS_INFO_AVAILABLE_FACE_DETECT_MODES,
                 ANDROID_STATISTICS_FACE_DETECT_MODE_OFF) !=
            ANDROID_STATISTICS_FACE_DETECT_MODE_OFF;
    parsed.scene_mode = ANDROID_CONTROL_SCENE_MODE_DISABLED;
    if (control_mode == ANDROID_CONTROL_MODE_USE_SCENE_MODE) {
        parsed.scene_mode = Mode(settings, ANDROID_CONTROL_SCENE_MODE, description.characteristics(),
                                 ANDROID_CONTROL_AVAILABLE_SCENE_MODES,
                                 ANDROID_CONTROL_SCENE_MODE_DISABLED);
        switch (parsed.scene_mode) {
            case ANDROID_CONTROL_SCENE_MODE_FACE_PRIORITY:
                parsed.face_priority = description.has_face_detection();
                break;
            case ANDROID_CONTROL_SCENE_MODE_ACTION:
            case ANDROID_CONTROL_SCENE_MODE_PORTRAIT:
            case ANDROID_CONTROL_SCENE_MODE_LANDSCAPE:
            case ANDROID_CONTROL_SCENE_MODE_NIGHT:
            case ANDROID_CONTROL_SCENE_MODE_HDR:
            case ANDROID_CONTROL_SCENE_MODE_SUNSET:
            case ANDROID_CONTROL_SCENE_MODE_CANDLELIGHT:
                parsed.ae_mode = ANDROID_CONTROL_AE_MODE_ON;
                parsed.awb_mode = ANDROID_CONTROL_AWB_MODE_AUTO;
                parsed.af_mode = description.has_lens()
                                         ? (parsed.scene_mode ==
                                                            ANDROID_CONTROL_SCENE_MODE_LANDSCAPE
                                                    ? ANDROID_CONTROL_AF_MODE_OFF
                                                    : ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE)
                                         : ANDROID_CONTROL_AF_MODE_OFF;
                parsed.white_balance.reset();
                parsed.frame_duration_ns.reset();
                if (parsed.scene_mode == ANDROID_CONTROL_SCENE_MODE_ACTION) {
                    parsed.scene_max_exposure_ns = 8'000'000;
                    parsed.scene_low_light_boost = true;
                } else if (parsed.scene_mode == ANDROID_CONTROL_SCENE_MODE_PORTRAIT) {
                    parsed.face_priority = description.has_face_detection();
                    parsed.look.contrast_delta = -0.10f;
                    parsed.look.saturation_scale = 0.95f;
                } else if (parsed.scene_mode == ANDROID_CONTROL_SCENE_MODE_LANDSCAPE) {
                    parsed.focus_distance = 0.0f;
                    parsed.look.contrast_delta = 0.08f;
                    parsed.look.saturation_scale = 1.15f;
                } else if (parsed.scene_mode == ANDROID_CONTROL_SCENE_MODE_NIGHT) {
                    parsed.min_frame_rate = std::min(parsed.min_frame_rate, 15);
                    parsed.scene_low_light_boost = true;
                    parsed.scene_shadow_lift_scale = 1.5;
                    parsed.scene_force_burst = true;
                } else if (parsed.scene_mode == ANDROID_CONTROL_SCENE_MODE_HDR) {
                    parsed.scene_ev_bias = -0.5;
                    parsed.scene_shadow_lift_scale = 1.8;
                    parsed.scene_force_burst = true;
                } else if (parsed.scene_mode == ANDROID_CONTROL_SCENE_MODE_SUNSET) {
                    parsed.scene_ev_bias = -0.33;
                    parsed.look.wb_scale = {1.18f, 0.84f};
                    parsed.look.saturation_scale = 1.15f;
                } else if (parsed.scene_mode == ANDROID_CONTROL_SCENE_MODE_CANDLELIGHT) {
                    parsed.scene_ev_bias = -0.25;
                    parsed.look.wb_scale = {1.28f, 0.72f};
                    parsed.scene_shadow_lift_scale = 1.3;
                }
                break;
            default:
                break;
        }
    }
    if (description.post_processing().has_value()) {
        ParsePostProcessing(settings, description, &parsed);
        ApplyEffect(Mode(settings, ANDROID_CONTROL_EFFECT_MODE, description.characteristics(),
                         ANDROID_CONTROL_AVAILABLE_EFFECTS, ANDROID_CONTROL_EFFECT_MODE_OFF),
                    *description.post_processing(), &parsed.look);
    }
    parsed.stabilize = description.stabilization().has_value() && high_speed.empty() &&
                       settings.GetU8(ANDROID_CONTROL_VIDEO_STABILIZATION_MODE) ==
                               ANDROID_CONTROL_VIDEO_STABILIZATION_MODE_ON;
    parsed.bokeh = description.bokeh().has_value() && high_speed.empty() &&
                   control_mode == ANDROID_CONTROL_MODE_USE_EXTENDED_SCENE_MODE &&
                   settings.GetU8(ANDROID_CONTROL_EXTENDED_SCENE_MODE) ==
                           ANDROID_CONTROL_EXTENDED_SCENE_MODE_BOKEH_STILL_CAPTURE;

    const auto pattern = settings.GetI32(ANDROID_SENSOR_TEST_PATTERN_MODE);
    parsed.black = pattern == ANDROID_SENSOR_TEST_PATTERN_MODE_SOLID_COLOR ||
                   pattern == ANDROID_SENSOR_TEST_PATTERN_MODE_BLACK;

    const Size array = description.active_array();
    if (description.has_isp()) {
        parsed.ae_region = ParseRegion(settings, ANDROID_CONTROL_AE_REGIONS, array);
    }
    const float max_zoom = description.max_zoom();
    const float zoom = std::clamp(settings.GetFloat(ANDROID_CONTROL_ZOOM_RATIO).value_or(1.0f),
                                  description.min_zoom(), max_zoom);
    if (std::abs(zoom - 1.0f) > kZoomEpsilon) {
        // Zoom ratio takes over; the crop region then stays the full array.
        parsed.region = Centered(array, static_cast<int32_t>(array.width / zoom),
                                 static_cast<int32_t>(array.height / zoom));
        parsed.view = parsed.region;
        parsed.result_crop_region = {0, 0, array.width, array.height};
        parsed.result_zoom_ratio = zoom;
        parsed.af_region = AfRegion(settings, array, parsed.region, /*zoomed=*/true);
        if (parsed.ae_region.has_value()) {
            parsed.ae_region = Within(parsed.region, *parsed.ae_region, array);
        }
        return parsed;
    }

    Rect crop = {0, 0, array.width, array.height};
    const auto region = settings.GetI32s(ANDROID_SCALER_CROP_REGION);
    if (region.size() == 4 && region[2] > 0 && region[3] > 0) {
        crop = {region[0], region[1], region[2], region[3]};
    }
    // Keep it inside the array and no smaller than the maximum zoom allows.
    const int32_t min_width = static_cast<int32_t>(std::ceil(array.width / max_zoom));
    const int32_t min_height = static_cast<int32_t>(std::ceil(array.height / max_zoom));
    crop.width = std::clamp(crop.width, min_width, array.width);
    crop.height = std::clamp(crop.height, min_height, array.height);
    crop.x = std::clamp(crop.x, 0, array.width - crop.width);
    crop.y = std::clamp(crop.y, 0, array.height - crop.height);
    parsed.region = crop;
    parsed.view = crop;
    parsed.result_crop_region = {crop.x, crop.y, crop.width, crop.height};
    parsed.result_zoom_ratio = 1.0f;
    parsed.af_region = AfRegion(settings, array, parsed.region, /*zoomed=*/false);
    return parsed;
}

Rect ToCaptureCoordinates(const Rect& region, Size active_array, Size capture,
                          const FieldOfView& field) {
    if (active_array.width <= 0 || active_array.height <= 0)
        return {0, 0, capture.width, capture.height};
    if (!field.IsFull()) {
        // What of the region the frame shows.
        const auto map = [](int32_t start, int32_t size, int32_t array, double field_start,
                            double field_size, int32_t capture_size) {
            const auto position = [&](int32_t value) {
                const double shown =
                        (static_cast<double>(value) / array - field_start) / field_size;
                return static_cast<int32_t>(
                        std::lround(std::clamp(shown, 0.0, 1.0) * capture_size));
            };
            const int32_t first = std::min(position(start), capture_size - 2);
            return std::pair(first, std::max(position(start + size) - first, 2));
        };
        const auto [x, width] = map(region.x, region.width, active_array.width, field.x,
                                    field.width, capture.width);
        const auto [y, height] = map(region.y, region.height, active_array.height, field.y,
                                     field.height, capture.height);
        return {x, y, width, height};
    }
    auto scale = [](int32_t value, int32_t to, int32_t from) {
        return static_cast<int32_t>(static_cast<int64_t>(value) * to / from);
    };
    Rect result = {scale(region.x, capture.width, active_array.width),
                   scale(region.y, capture.height, active_array.height),
                   scale(region.width, capture.width, active_array.width),
                   scale(region.height, capture.height, active_array.height)};
    result.width = std::clamp(result.width, 2, capture.width);
    result.height = std::clamp(result.height, 2, capture.height);
    result.x = std::clamp(result.x, 0, capture.width - result.width);
    result.y = std::clamp(result.y, 0, capture.height - result.height);
    return result;
}

Fraction ChooseFrameInterval(const std::vector<Fraction>& intervals, int32_t max_fps) {
    if (intervals.empty()) return {1, 30};
    for (const auto& interval : intervals) {
        const int64_t ns = interval.ToNanoseconds();
        if (ns <= 0) continue;
        // Allow a little slack, e.g. 1001/30000 for 30 fps.
        if (1e9 / static_cast<double>(ns) <= max_fps + 0.5) return interval;
    }
    return intervals.back();
}

Metadata BuildResult(const Metadata& settings, const RequestSettings& parsed, int64_t timestamp_ns,
                     uint8_t pipeline_depth) {
    Metadata result = settings;
    result.Set(ANDROID_SCALER_CROP_REGION, std::vector<int32_t>(parsed.result_crop_region.begin(),
                                                                parsed.result_crop_region.end()));
    result.SetFloat(ANDROID_CONTROL_ZOOM_RATIO, parsed.result_zoom_ratio);
    result.SetU8(ANDROID_CONTROL_AE_MODE, parsed.ae_mode);
    result.SetU8(ANDROID_CONTROL_AWB_MODE, parsed.awb_mode);
    if (parsed.scene_mode != ANDROID_CONTROL_SCENE_MODE_DISABLED &&
        parsed.scene_mode != ANDROID_CONTROL_SCENE_MODE_FACE_PRIORITY) {
        result.SetU8(ANDROID_CONTROL_SCENE_MODE, parsed.scene_mode);
        result.SetU8(ANDROID_CONTROL_AF_MODE, parsed.af_mode);
        if (parsed.scene_mode == ANDROID_CONTROL_SCENE_MODE_LANDSCAPE) {
            result.SetFloat(ANDROID_LENS_FOCUS_DISTANCE, parsed.focus_distance);
        }
    }
    result.SetU8(ANDROID_CONTROL_VIDEO_STABILIZATION_MODE,
                 parsed.stabilize ? ANDROID_CONTROL_VIDEO_STABILIZATION_MODE_ON
                                  : ANDROID_CONTROL_VIDEO_STABILIZATION_MODE_OFF);
    if (parsed.bokeh) {
        result.SetU8(ANDROID_CONTROL_MODE, ANDROID_CONTROL_MODE_USE_EXTENDED_SCENE_MODE);
        result.SetU8(ANDROID_CONTROL_EXTENDED_SCENE_MODE,
                     ANDROID_CONTROL_EXTENDED_SCENE_MODE_BOKEH_STILL_CAPTURE);
    } else if (settings.Find(ANDROID_CONTROL_EXTENDED_SCENE_MODE).has_value()) {
        result.SetU8(ANDROID_CONTROL_EXTENDED_SCENE_MODE,
                     ANDROID_CONTROL_EXTENDED_SCENE_MODE_DISABLED);
    }
    result.SetU8(ANDROID_CONTROL_AE_ANTIBANDING_MODE, parsed.antibanding_mode);
    result.Set(ANDROID_CONTROL_AE_TARGET_FPS_RANGE,
               std::vector<int32_t>{parsed.fps_range[0], parsed.fps_range[1]});
    result.SetI32(ANDROID_CONTROL_AE_EXPOSURE_COMPENSATION, parsed.ae_compensation);
    result.SetU8(ANDROID_STATISTICS_FACE_DETECT_MODE,
                 parsed.face_detection ? ANDROID_STATISTICS_FACE_DETECT_MODE_SIMPLE
                                       : ANDROID_STATISTICS_FACE_DETECT_MODE_OFF);
    result.SetI64(ANDROID_SENSOR_TIMESTAMP, timestamp_ns);
    result.SetU8(ANDROID_REQUEST_PIPELINE_DEPTH, pipeline_depth);

    const uint8_t ae_state = parsed.ae_mode == ANDROID_CONTROL_AE_MODE_OFF
                                     ? ANDROID_CONTROL_AE_STATE_INACTIVE
                             : parsed.ae_lock ? ANDROID_CONTROL_AE_STATE_LOCKED
                                              : ANDROID_CONTROL_AE_STATE_CONVERGED;
    result.SetU8(ANDROID_CONTROL_AE_STATE, ae_state);
    result.SetU8(ANDROID_CONTROL_AWB_STATE, parsed.awb_mode != ANDROID_CONTROL_AWB_MODE_AUTO
                                                    ? ANDROID_CONTROL_AWB_STATE_INACTIVE
                                            : parsed.awb_lock
                                                    ? ANDROID_CONTROL_AWB_STATE_LOCKED
                                                    : ANDROID_CONTROL_AWB_STATE_CONVERGED);
    result.SetU8(ANDROID_CONTROL_AF_STATE, ANDROID_CONTROL_AF_STATE_INACTIVE);
    result.SetU8(ANDROID_FLASH_STATE, ANDROID_FLASH_STATE_UNAVAILABLE);
    result.SetU8(ANDROID_LENS_STATE, ANDROID_LENS_STATE_STATIONARY);
    result.SetU8(ANDROID_STATISTICS_SCENE_FLICKER, ANDROID_STATISTICS_SCENE_FLICKER_NONE);
    return result;
}

}  // namespace aidl::android::hardware::camera::mainline
