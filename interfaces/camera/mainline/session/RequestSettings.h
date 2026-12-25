/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <vector>

#include "convert/Image.h"
#include "device/CameraDescription.h"
#include "isp/SoftIsp.h"
#include "utils/Metadata.h"

namespace aidl::android::hardware::camera::mainline {

// The parts of a request's settings the session acts on.
struct RequestSettings {
    // AE target fps range, validated against the available ranges.
    std::array<int32_t, 2> fps_range = {0, 0};
    // AE may not expose longer than this frame rate allows.
    int32_t min_frame_rate = 0;
    // Only every so many frames are used (the preview of high speed sessions).
    int32_t frame_step = 1;
    int32_t ae_compensation = 0;
    std::optional<int64_t> exposure_time_ns;
    std::optional<int32_t> sensitivity;
    // Of manual exposures; frames are not shorter than the capture mode's.
    std::optional<int64_t> frame_duration_ns;
    int32_t post_raw_sensitivity_boost = 100;
    // Mains frequency exposures have to suit, 0 for any.
    int32_t mains_hz = 0;
    uint8_t antibanding_mode = 0;
    bool ae_lock = false;
    bool awb_lock = false;
    uint8_t awb_mode = 0;
    // How the image has to look, and with AWB_MODE_OFF the gains of red and
    // blue relative to green (keeps the last ones when not set).
    IspLook look;
    // A still capture with HIGH_QUALITY noise reduction or edge enhancement,
    // which take the software ISP.
    bool high_quality_still = false;
    std::optional<std::array<double, 2>> white_balance;
    // BLACK or SOLID_COLOR test pattern: output black frames.
    bool black = false;

    // For the flash: ANDROID_CONTROL_AE_MODE, ANDROID_FLASH_MODE,
    // ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER, and whether the capture intent
    // is STILL_CAPTURE.
    uint8_t ae_mode = 0;
    uint8_t flash_mode = 0;
    uint8_t precapture_trigger = 0;
    bool still_capture = false;

    // ANDROID_CONTROL_AF_MODE, ANDROID_CONTROL_AF_TRIGGER and, for AF_MODE_OFF,
    // ANDROID_LENS_FOCUS_DISTANCE.
    uint8_t af_mode = 0;
    uint8_t af_trigger = 0;
    float focus_distance = 0.0f;
    // Optional AE metering window in active array coordinates.
    std::optional<Rect> ae_region;
    // The rest of the frame does not count at all.
    bool ae_region_only = false;
    // Window AF looks at, in active array coordinates: the request's AF
    // region, or the middle of the field of view.
    Rect af_region;

    // Report faces, and let them decide what to expose for and focus on.
    bool face_detection = false;
    bool face_priority = false;
    // Active scene mode when CONTROL_MODE_USE_SCENE_MODE is selected.
    uint8_t scene_mode = 0;
    double scene_ev_bias = 0.0;
    std::optional<int64_t> scene_max_exposure_ns;
    bool scene_low_light_boost = false;
    double scene_shadow_lift_scale = 1.0;
    bool scene_force_burst = false;
    // The video and preview images have to be stabilised, of which less than the
    // field of view is shown then.
    bool stabilize = false;
    // Dual-camera bokeh still capture (CONTROL_EXTENDED_SCENE_MODE_BOKEH_STILL_CAPTURE).
    bool bokeh = false;

    // Field of view to output, in active array coordinates.
    Rect region;
    // The same for the camera that the app sees, also in the settings for a lens
    // of a logical multi-camera.
    Rect view;
    // What the result reports for it.
    std::array<int32_t, 4> result_crop_region = {0, 0, 0, 0};
    float result_zoom_ratio = 1.0f;
};

// For requests of a high speed session, `high_speed` is what it can do, one
// entry per frame rate, and `settings` come from HighSpeedSettings().
RequestSettings ParseSettings(const Metadata& settings, const CameraDescription& description,
                              const std::vector<HighSpeedOutput>& high_speed = {});

// The settings of a request with those that high speed sessions do not let the
// app choose: automatic 3A, and post-processing in FAST modes.
Metadata HighSpeedSettings(const Metadata& settings, const CameraDescription& description);

// Maps a rectangle in active array coordinates to a capture frame of
// `capture`, which covers the full active array.
Rect ToCaptureCoordinates(const Rect& region, Size active_array, Size capture,
                          const FieldOfView& field = {});

// Picks the frame interval (from `intervals`, shortest first) for a target
// fps range: the fastest one within `max_fps`, or the slowest if all are
// faster.
Fraction ChooseFrameInterval(const std::vector<Fraction>& intervals, int32_t max_fps);

// Result metadata of a request: its settings with the values actually used,
// plus the dynamic keys.
Metadata BuildResult(const Metadata& settings, const RequestSettings& parsed, int64_t timestamp_ns,
                     uint8_t pipeline_depth);

}  // namespace aidl::android::hardware::camera::mainline
