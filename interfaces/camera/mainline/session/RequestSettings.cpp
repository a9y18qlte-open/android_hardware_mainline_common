/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#include "session/RequestSettings.h"

#include <algorithm>
#include <cmath>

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

// The first AF region with a weight, clamped to the array; the middle of
// `field` if there is none.
Rect AfRegion(const Metadata& settings, Size array, const Rect& field) {
    if (auto region = ParseRegion(settings, ANDROID_CONTROL_AF_REGIONS, array)) {
        return *region;
    }
    const int32_t width = field.width * kAfWindowPercent / 100;
    const int32_t height = field.height * kAfWindowPercent / 100;
    return {field.x + (field.width - width) / 2, field.y + (field.height - height) / 2, width,
            height};
}

}  // namespace

RequestSettings ParseSettings(const Metadata& settings, const CameraDescription& description) {
    RequestSettings parsed;

    const auto fps = settings.GetI32s(ANDROID_CONTROL_AE_TARGET_FPS_RANGE);
    const auto& ranges = description.fps_ranges();
    if (fps.size() == 2 && std::find(ranges.begin(), ranges.end(),
                                     std::array<int32_t, 2>{fps[0], fps[1]}) != ranges.end()) {
        parsed.fps_range = {fps[0], fps[1]};
    } else {
        parsed.fps_range = DefaultFpsRange(description, /*fixed=*/false);
    }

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
    parsed.flash_mode = settings.GetU8(ANDROID_FLASH_MODE).value_or(ANDROID_FLASH_MODE_OFF);
    parsed.precapture_trigger = settings.GetU8(ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER)
                                        .value_or(ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER_IDLE);
    parsed.still_capture = settings.GetU8(ANDROID_CONTROL_CAPTURE_INTENT) ==
                           ANDROID_CONTROL_CAPTURE_INTENT_STILL_CAPTURE;

    parsed.af_mode = settings.GetU8(ANDROID_CONTROL_AF_MODE).value_or(ANDROID_CONTROL_AF_MODE_OFF);
    parsed.af_trigger = settings.GetU8(ANDROID_CONTROL_AF_TRIGGER)
                                .value_or(ANDROID_CONTROL_AF_TRIGGER_IDLE);
    parsed.focus_distance = std::max(settings.GetFloat(ANDROID_LENS_FOCUS_DISTANCE).value_or(0.0f),
                                     0.0f);

    const auto pattern = settings.GetI32(ANDROID_SENSOR_TEST_PATTERN_MODE);
    parsed.black = pattern == ANDROID_SENSOR_TEST_PATTERN_MODE_SOLID_COLOR ||
                   pattern == ANDROID_SENSOR_TEST_PATTERN_MODE_BLACK;

    const Size array = description.active_array();
    if (description.has_isp()) {
        parsed.ae_region = ParseRegion(settings, ANDROID_CONTROL_AE_REGIONS, array);
    }
    const float max_zoom = description.max_zoom();
    const float zoom = std::clamp(settings.GetFloat(ANDROID_CONTROL_ZOOM_RATIO).value_or(1.0f),
                                  1.0f, max_zoom);
    if (zoom > 1.0f + kZoomEpsilon) {
        // Zoom ratio takes over; the crop region then stays the full array.
        parsed.region = Centered(array, static_cast<int32_t>(array.width / zoom),
                                 static_cast<int32_t>(array.height / zoom));
        parsed.result_crop_region = {0, 0, array.width, array.height};
        parsed.result_zoom_ratio = zoom;
        parsed.af_region = AfRegion(settings, array, parsed.region);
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
    parsed.result_crop_region = {crop.x, crop.y, crop.width, crop.height};
    parsed.result_zoom_ratio = 1.0f;
    parsed.af_region = AfRegion(settings, array, parsed.region);
    return parsed;
}

Rect ToCaptureCoordinates(const Rect& region, Size active_array, Size capture) {
    if (active_array.width <= 0 || active_array.height <= 0)
        return {0, 0, capture.width, capture.height};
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
    result.SetU8(ANDROID_CONTROL_AE_ANTIBANDING_MODE, parsed.antibanding_mode);
    result.Set(ANDROID_CONTROL_AE_TARGET_FPS_RANGE,
               std::vector<int32_t>{parsed.fps_range[0], parsed.fps_range[1]});
    result.SetI32(ANDROID_CONTROL_AE_EXPOSURE_COMPENSATION, parsed.ae_compensation);
    result.SetI64(ANDROID_SENSOR_TIMESTAMP, timestamp_ns);
    result.SetU8(ANDROID_REQUEST_PIPELINE_DEPTH, pipeline_depth);

    const uint8_t ae_state = parsed.ae_mode == ANDROID_CONTROL_AE_MODE_OFF
                                     ? ANDROID_CONTROL_AE_STATE_INACTIVE
                             : parsed.ae_lock ? ANDROID_CONTROL_AE_STATE_LOCKED
                                              : ANDROID_CONTROL_AE_STATE_CONVERGED;
    result.SetU8(ANDROID_CONTROL_AE_STATE, ae_state);
    result.SetU8(ANDROID_CONTROL_AWB_STATE, parsed.awb_lock ? ANDROID_CONTROL_AWB_STATE_LOCKED
                                                            : ANDROID_CONTROL_AWB_STATE_CONVERGED);
    result.SetU8(ANDROID_CONTROL_AF_STATE, ANDROID_CONTROL_AF_STATE_INACTIVE);
    result.SetU8(ANDROID_FLASH_STATE, ANDROID_FLASH_STATE_UNAVAILABLE);
    result.SetU8(ANDROID_LENS_STATE, ANDROID_LENS_STATE_STATIONARY);
    result.SetU8(ANDROID_STATISTICS_SCENE_FLICKER, ANDROID_STATISTICS_SCENE_FLICKER_NONE);
    return result;
}

}  // namespace aidl::android::hardware::camera::mainline
