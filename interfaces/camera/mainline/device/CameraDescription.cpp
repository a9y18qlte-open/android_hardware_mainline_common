/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "MainlineCamera_Description"

#include "device/CameraDescription.h"

#include <iterator>
#include <algorithm>
#include <cmath>
#include <set>

#include <aidl/android/hardware/camera/metadata/RequestAvailableColorSpaceProfilesMap.h>
#include <aidl/android/hardware/camera/metadata/RequestAvailableDynamicRangeProfilesMap.h>
#include <aidl/android/hardware/camera/metadata/ScalerAvailableStreamUseCases.h>
#include <aidl/android/hardware/camera/metadata/SensorPixelMode.h>
#include <aidl/android/hardware/graphics/common/Dataspace.h>
#include <aidl/android/hardware/graphics/common/PixelFormat.h>
#include <android-base/logging.h>
#include <android-base/stringprintf.h>
#include <system/camera_metadata.h>

#include "device/LensSet.h"
#include "face/FaceTracker.h"
#include "isp/Autofocus.h"
#include "isp/HardwareIsp.h"
#include "isp/IspTuning.h"
#include "isp/RawColor.h"
#include "isp/SoftIsp.h"

namespace aidl::android::hardware::camera::mainline {

namespace {

using ::aidl::android::hardware::graphics::common::Dataspace;
using ::aidl::android::hardware::graphics::common::PixelFormat;
using ::android::base::StringPrintf;

// Largest digital zoom (center crop and upscale).
constexpr float kMaxDigitalZoom = 8.0f;

// V4L2 knows nothing about optics. These nominal values, a 3.6 mm wide
// sensor behind a 70 degree (horizontal) lens at f/2.0, are typical for
// webcams and phone front cameras; they only feed field of view
// calculations of apps.
constexpr float kNominalSensorWidthMm = 3.6f;
constexpr float kNominalHorizontalFovDegrees = 70.0f;
constexpr float kNominalAperture = 2.0f;
// Hyperfocal distance reported for a focusing lens, in diopters.
constexpr float kHyperfocalDiopters = 0.5f;

// Time the JPEG encoder is assumed to take per pixel, for the stall
// duration of JPEG streams.
constexpr int64_t kJpegStallNsPerPixel = 40;

// Room for the APP1 segment (EXIF and thumbnail) on top of the image data.
constexpr int32_t kJpegHeaderSize = 256 * 1024;

// Frame rate below which the lower end of the fps ranges does not go.
constexpr int32_t kMinRangeFrameRate = 15;

// Longest manual exposure. The capture hardware has to see a frame start at
// least every 500 ms.
constexpr int64_t kMaxExposureNs = 400'000'000;

// Switching the sensor to the raw mode and back interrupts the other streams.
constexpr int64_t kRawStallNs = 300'000'000;

constexpr int32_t kThumbnailSizes[] = {0,   0,   176, 144, 240, 144, 256,
                                       144, 240, 160, 256, 154, 240, 180};

// Requests keys the session handles.
const std::vector<int32_t> kRequestKeys = {
        ANDROID_COLOR_CORRECTION_ABERRATION_MODE,
        ANDROID_CONTROL_AE_ANTIBANDING_MODE,
        ANDROID_CONTROL_AE_EXPOSURE_COMPENSATION,
        ANDROID_CONTROL_AE_LOCK,
        ANDROID_CONTROL_AE_MODE,
        ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER,
        ANDROID_CONTROL_AE_TARGET_FPS_RANGE,
        ANDROID_CONTROL_AF_MODE,
        ANDROID_CONTROL_AF_TRIGGER,
        ANDROID_CONTROL_AWB_LOCK,
        ANDROID_CONTROL_AWB_MODE,
        ANDROID_CONTROL_CAPTURE_INTENT,
        ANDROID_CONTROL_EFFECT_MODE,
        ANDROID_CONTROL_MODE,
        ANDROID_CONTROL_SCENE_MODE,
        ANDROID_CONTROL_VIDEO_STABILIZATION_MODE,
        ANDROID_CONTROL_ZOOM_RATIO,
        ANDROID_EDGE_MODE,
        ANDROID_FLASH_MODE,
        ANDROID_HOT_PIXEL_MODE,
        ANDROID_JPEG_GPS_COORDINATES,
        ANDROID_JPEG_GPS_PROCESSING_METHOD,
        ANDROID_JPEG_GPS_TIMESTAMP,
        ANDROID_JPEG_ORIENTATION,
        ANDROID_JPEG_QUALITY,
        ANDROID_JPEG_THUMBNAIL_QUALITY,
        ANDROID_JPEG_THUMBNAIL_SIZE,
        ANDROID_LENS_APERTURE,
        ANDROID_LENS_FOCAL_LENGTH,
        ANDROID_LENS_OPTICAL_STABILIZATION_MODE,
        ANDROID_NOISE_REDUCTION_MODE,
        ANDROID_SCALER_CROP_REGION,
        ANDROID_SENSOR_TEST_PATTERN_MODE,
        ANDROID_STATISTICS_FACE_DETECT_MODE,
        ANDROID_STATISTICS_HOT_PIXEL_MAP_MODE,
        ANDROID_STATISTICS_LENS_SHADING_MAP_MODE,
};

// Result keys the session reports, in addition to the request keys.
const std::vector<int32_t> kResultOnlyKeys = {
        ANDROID_CONTROL_AE_STATE,  ANDROID_CONTROL_AF_STATE,
        ANDROID_CONTROL_AWB_STATE, ANDROID_FLASH_STATE,
        ANDROID_LENS_STATE,        ANDROID_REQUEST_PIPELINE_DEPTH,
        ANDROID_SENSOR_TIMESTAMP,  ANDROID_STATISTICS_SCENE_FLICKER,
};

bool IsJpegDataspace(Dataspace dataspace) {
    // The framework uses JFIF; VTS also configures JPEG streams with UNKNOWN.
    return dataspace == Dataspace::JFIF || dataspace == Dataspace::UNKNOWN;
}

}  // namespace

std::shared_ptr<const CameraDescription> CameraDescription::Create(const CameraCandidate& candidate,
                                                                   int32_t flash_levels) {
    std::shared_ptr<CameraDescription> description(new CameraDescription(candidate, flash_levels));
    if (description->planner_.OutputSizes().empty()) {
        LOG(ERROR) << candidate.key << ": no usable output size";
        return nullptr;
    }
    description->BuildCharacteristics();
    return description;
}

std::shared_ptr<const CameraDescription> CameraDescription::CreateLogical(
        std::shared_ptr<const LensSet> lenses) {
    std::shared_ptr<CameraDescription> description(
            new CameraDescription(*(*lenses)[lenses->main()].description));
    description->min_zoom_ = lenses->min_zoom();
    description->max_zoom_ = lenses->max_zoom();

    Metadata& m = description->characteristics_;
    m.Set(ANDROID_CONTROL_ZOOM_RATIO_RANGE,
          std::vector<float>{description->min_zoom_, description->max_zoom_});
    m.SetFloat(ANDROID_SCALER_AVAILABLE_MAX_DIGITAL_ZOOM, description->max_zoom_);
    std::vector<uint8_t> ids;
    for (const auto& lens : lenses->lenses()) {
        ids.insert(ids.end(), lens.id.begin(), lens.id.end());
        ids.push_back(0);
    }
    m.Set(ANDROID_LOGICAL_MULTI_CAMERA_PHYSICAL_IDS, ids);
    // Every sensor starts its frames when it likes.
    m.SetU8(ANDROID_LOGICAL_MULTI_CAMERA_SENSOR_SYNC_TYPE,
            ANDROID_LOGICAL_MULTI_CAMERA_SENSOR_SYNC_TYPE_APPROXIMATE);

    // Zooming may change the lens at any time: no faster than all of them can.
    int32_t max_rate = INT32_MAX;
    for (const auto& lens : lenses->lenses()) {
        max_rate = std::min(max_rate, lens.description->fps_ranges().back()[1]);
    }
    auto& ranges = description->fps_ranges_;
    ranges.erase(std::remove_if(ranges.begin(), ranges.end(),
                                [&](const auto& range) { return range[1] > max_rate; }),
                 ranges.end());
    std::vector<int32_t> fps_ranges;
    for (const auto& range : ranges) fps_ranges.insert(fps_ranges.end(), range.begin(), range.end());
    m.Set(ANDROID_CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES, fps_ranges);
    if (const auto entry = m.Find(ANDROID_SCALER_AVAILABLE_MIN_FRAME_DURATIONS)) {
        std::vector<int64_t> durations(entry->data.i64, entry->data.i64 + entry->count);
        for (size_t i = 3; i < durations.size(); i += 4) {
            durations[i] = std::max<int64_t>(durations[i], 1'000'000'000LL / max_rate);
        }
        m.Set(ANDROID_SCALER_AVAILABLE_MIN_FRAME_DURATIONS, durations);
    }
    description->stabilization_.reset();
    m.SetU8(ANDROID_CONTROL_AVAILABLE_VIDEO_STABILIZATION_MODES,
            ANDROID_CONTROL_VIDEO_STABILIZATION_MODE_OFF);
    m.Erase(ANDROID_REQUEST_AVAILABLE_SESSION_KEYS);
    description->high_speed_outputs_.clear();
    m.Erase(ANDROID_CONTROL_AVAILABLE_HIGH_SPEED_VIDEO_CONFIGURATIONS);

    std::vector<uint8_t> capabilities;
    if (const auto entry = m.Find(ANDROID_REQUEST_AVAILABLE_CAPABILITIES)) {
        std::copy_if(entry->data.u8, entry->data.u8 + entry->count, std::back_inserter(capabilities),
                     [](uint8_t capability) {
                         return capability !=
                                ANDROID_REQUEST_AVAILABLE_CAPABILITIES_CONSTRAINED_HIGH_SPEED_VIDEO;
                     });
    }
    capabilities.push_back(ANDROID_REQUEST_AVAILABLE_CAPABILITIES_LOGICAL_MULTI_CAMERA);
    m.Set(ANDROID_REQUEST_AVAILABLE_CAPABILITIES, capabilities);
    std::vector<int32_t> result_keys = m.GetI32s(ANDROID_REQUEST_AVAILABLE_RESULT_KEYS);
    result_keys.push_back(ANDROID_LOGICAL_MULTI_CAMERA_ACTIVE_PHYSICAL_ID);
    m.Set(ANDROID_REQUEST_AVAILABLE_RESULT_KEYS, result_keys);
    m.Set(ANDROID_REQUEST_AVAILABLE_CHARACTERISTICS_KEYS, m.Tags());

    description->lenses_ = std::move(lenses);
    return description;
}

std::shared_ptr<const CameraDescription> CameraDescription::WithBokeh(BokehInfo bokeh) const {
    std::shared_ptr<CameraDescription> description(new CameraDescription(*this));
    Metadata& m = description->characteristics_;
    auto append_unique_u8 = [&](uint32_t tag, uint8_t value) {
        std::vector<uint8_t> values;
        if (const auto entry = m.Find(tag)) {
            values.assign(entry->data.u8, entry->data.u8 + entry->count);
        }
        if (std::find(values.begin(), values.end(), value) == values.end()) {
            values.push_back(value);
            m.Set(tag, values);
        }
    };
    auto append_unique_i32 = [&](uint32_t tag, int32_t value) {
        std::vector<int32_t> values = m.GetI32s(tag);
        if (std::find(values.begin(), values.end(), value) == values.end()) {
            values.push_back(value);
            m.Set(tag, values);
        }
    };
    append_unique_u8(ANDROID_CONTROL_AVAILABLE_MODES, ANDROID_CONTROL_MODE_USE_EXTENDED_SCENE_MODE);
    m.Set(ANDROID_CONTROL_AVAILABLE_EXTENDED_SCENE_MODE_MAX_SIZES,
          std::vector<int32_t>{ANDROID_CONTROL_EXTENDED_SCENE_MODE_DISABLED, 0, 0,
                               ANDROID_CONTROL_EXTENDED_SCENE_MODE_BOKEH_STILL_CAPTURE,
                               bokeh.max_size.width, bokeh.max_size.height});
    m.Set(ANDROID_CONTROL_AVAILABLE_EXTENDED_SCENE_MODE_ZOOM_RATIO_RANGES,
          std::vector<float>{1.0f, 1.0f});
    append_unique_i32(ANDROID_REQUEST_AVAILABLE_SESSION_KEYS, ANDROID_CONTROL_EXTENDED_SCENE_MODE);
    append_unique_i32(ANDROID_REQUEST_AVAILABLE_REQUEST_KEYS, ANDROID_CONTROL_EXTENDED_SCENE_MODE);
    append_unique_i32(ANDROID_REQUEST_AVAILABLE_RESULT_KEYS, ANDROID_CONTROL_EXTENDED_SCENE_MODE);
    m.Set(ANDROID_REQUEST_AVAILABLE_CHARACTERISTICS_KEYS, m.Tags());
    description->bokeh_ = std::move(bokeh);
    return description;
}

CameraDescription::CameraDescription(const CameraCandidate& candidate, int32_t flash_levels)
    : candidate_(candidate),
      flash_levels_(flash_levels),
      planner_(candidate.formats,
               candidate.gpu_scaling && candidate.pipeline != nullptr &&
                               !candidate.pipeline->isp_paths.empty()
                       ? HardwareIsp::kMaxWidth
                       : 0) {}

void CameraDescription::BuildCharacteristics() {
    const Size array = planner_.MaxSize();
    max_zoom_ = kMaxDigitalZoom;
    jpeg_max_size_ = static_cast<int32_t>(
            std::min<int64_t>(array.Area() * 3 / 2 + kJpegHeaderSize, INT32_MAX));

    // Fixed ranges for every frame rate, plus variable ones reaching down to
    // kMinRangeFrameRate unless they would narrow the field of view.
    std::set<std::array<int32_t, 2>> ranges;
    for (const int32_t rate : planner_.FrameRates()) {
        ranges.insert({rate, rate});
        if (rate > kMinRangeFrameRate && planner_.HasFullField(rate)) {
            ranges.insert({kMinRangeFrameRate, rate});
        }
    }
    fps_ranges_.assign(ranges.begin(), ranges.end());
    std::sort(fps_ranges_.begin(), fps_ranges_.end(), [](const auto& a, const auto& b) {
        return a[1] != b[1] ? a[1] < b[1] : a[0] < b[0];
    });
    int32_t min_rate = INT32_MAX;
    for (const auto& range : fps_ranges_) min_rate = std::min(min_rate, range[0]);
    int64_t max_frame_duration_ns = 1'000'000'000LL / std::max(min_rate, 1);

    float physical_width = kNominalSensorWidthMm;
    focal_length_ =
            physical_width / (2.0f * std::tan(kNominalHorizontalFovDegrees / 2.0f * M_PI / 180.0f));
    aperture_ = kNominalAperture;
    std::optional<IspTuning> tuning;
    if (candidate_.properties.tuning.has_value()) {
        tuning = LoadIspTuning(*candidate_.properties.tuning);
    }
    if (tuning.has_value()) magnification_ = tuning->magnification;
    if (tuning.has_value() && tuning->lens.has_value()) {
        focal_length_ = tuning->lens->focal_length;
        aperture_ = tuning->lens->aperture;
        physical_width = 2.0f * focal_length_ *
                         std::tan(tuning->lens->horizontal_fov / 2.0f * M_PI / 180.0f);
    }
    const float physical_height =
            physical_width * static_cast<float>(array.height) / static_cast<float>(array.width);

    Metadata& m = characteristics_;

    if (tuning.has_value()) BuildRawOutput(*tuning);

    // android.colorCorrection: nothing to correct, FAST is the same as OFF.
    m.Set(ANDROID_COLOR_CORRECTION_AVAILABLE_ABERRATION_MODES,
          std::vector<uint8_t>{ANDROID_COLOR_CORRECTION_ABERRATION_MODE_OFF,
                               ANDROID_COLOR_CORRECTION_ABERRATION_MODE_FAST});

    // android.control
    m.Set(ANDROID_CONTROL_AE_AVAILABLE_ANTIBANDING_MODES,
          antibanding_modes());
    ae_modes_ = {ANDROID_CONTROL_AE_MODE_ON};
    if (has_flash()) {
        ae_modes_.push_back(ANDROID_CONTROL_AE_MODE_ON_AUTO_FLASH);
        ae_modes_.push_back(ANDROID_CONTROL_AE_MODE_ON_ALWAYS_FLASH);
        ae_modes_.push_back(ANDROID_CONTROL_AE_MODE_ON_AUTO_FLASH_REDEYE);
    }
    if (has_isp()) {
        post_raw_boost_range_ = {100, 800};
        m.Set(ANDROID_CONTROL_POST_RAW_SENSITIVITY_BOOST_RANGE,
              std::vector<int32_t>{post_raw_boost_range_[0], post_raw_boost_range_[1]});
        if (candidate_.sensor_exposure.has_value()) {
            const auto& se = *candidate_.sensor_exposure;
            const GainModel gain_model = tuning.has_value() ? tuning->gain_model : GainModel{};
            const auto max_factor = gain_model.Factor(se.gain.maximum, se.gain.minimum);
            const int64_t min_ns = std::max<int64_t>(
                    1'000, static_cast<int64_t>(std::max(se.exposure.minimum, 1)) * se.line_ns);
            const int64_t max_ns = std::min<int64_t>(
                    static_cast<int64_t>(std::max(se.exposure.maximum, se.longest)) * se.line_ns,
                    kMaxExposureNs);
            if (max_factor.has_value() && *max_factor >= 1.0 && max_ns >= min_ns) {
                const int32_t max_iso = std::max<int32_t>(
                        kBaseIso, static_cast<int32_t>(std::lround(kBaseIso * *max_factor)));
                exposure_time_range_ = {min_ns, max_ns};
                max_frame_duration_ns = std::max(max_frame_duration_ns, max_ns);
                sensitivity_range_ = {kBaseIso, max_iso};
                ae_modes_.insert(ae_modes_.begin(), ANDROID_CONTROL_AE_MODE_OFF);
            }
        }
        ae_modes_.push_back(ANDROID_CONTROL_AE_MODE_ON_LOW_LIGHT_BOOST_BRIGHTNESS_PRIORITY);
        m.Set(ANDROID_CONTROL_LOW_LIGHT_BOOST_INFO_LUMINANCE_RANGE,
              std::vector<float>{0.3f, 30.0f});
    }
    m.Set(ANDROID_CONTROL_AE_AVAILABLE_MODES, ae_modes_);
    if (has_manual_exposure() && raw_output_.has_value() && !raw_output_->shading_map.empty()) {
        post_processing_ = PostProcessing{
                .ccm = *tuning->ccm,
                .tone_curve = SampleToneCurve([&](double linear) {
                    return ToneCurve(linear, tuning->contrast);
                })};
    }
    // Modes of a processing step that can be switched off.
    const auto step_modes = [this](uint8_t off, uint8_t fast, uint8_t high_quality) {
        return post_processing_.has_value() ? std::vector<uint8_t>{off, fast, high_quality}
                                            : std::vector<uint8_t>{off};
    };
    std::vector<int32_t> fps_ranges;
    for (const auto& range : fps_ranges_) {
        fps_ranges.push_back(range[0]);
        fps_ranges.push_back(range[1]);
    }
    m.Set(ANDROID_CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES, fps_ranges);
    // The software ISP is too slow for these.
    if (candidate_.pipeline != nullptr && !candidate_.pipeline->isp_paths.empty()) {
        high_speed_outputs_ = planner_.HighSpeedOutputs();
    }
    if (!high_speed_outputs_.empty()) {
        std::vector<int32_t> configurations;
        for (const auto& [size, rate] : high_speed_outputs_) {
            const int32_t batch = rate / kHighSpeedPreviewRate;
            for (const int32_t min_rate : {kHighSpeedPreviewRate, rate}) {
                configurations.insert(configurations.end(),
                                      {size.width, size.height, min_rate, rate, batch});
            }
        }
        m.Set(ANDROID_CONTROL_AVAILABLE_HIGH_SPEED_VIDEO_CONFIGURATIONS, configurations);
    }
    ae_compensation_range_ =
            has_isp() ? std::array<int32_t, 2>{-6, 6} : std::array<int32_t, 2>{0, 0};
    m.Set(ANDROID_CONTROL_AE_COMPENSATION_RANGE,
          std::vector<int32_t>{ae_compensation_range_[0], ae_compensation_range_[1]});
    m.Set(ANDROID_CONTROL_AE_COMPENSATION_STEP, std::vector<camera_metadata_rational_t>{{1, 2}});
    m.SetU8(ANDROID_CONTROL_AE_LOCK_AVAILABLE, ANDROID_CONTROL_AE_LOCK_AVAILABLE_TRUE);
    std::vector<uint8_t> af_modes = {ANDROID_CONTROL_AF_MODE_OFF};
    if (has_lens()) {
        af_modes.insert(af_modes.end(), {ANDROID_CONTROL_AF_MODE_AUTO, ANDROID_CONTROL_AF_MODE_MACRO,
                                         ANDROID_CONTROL_AF_MODE_CONTINUOUS_VIDEO,
                                         ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE});
    }
    m.Set(ANDROID_CONTROL_AF_AVAILABLE_MODES, af_modes);
    std::vector<uint8_t> effects = {ANDROID_CONTROL_EFFECT_MODE_OFF};
    if (post_processing_.has_value()) {
        effects.insert(effects.end(),
                       {ANDROID_CONTROL_EFFECT_MODE_MONO, ANDROID_CONTROL_EFFECT_MODE_NEGATIVE,
                        ANDROID_CONTROL_EFFECT_MODE_SOLARIZE, ANDROID_CONTROL_EFFECT_MODE_SEPIA,
                        ANDROID_CONTROL_EFFECT_MODE_POSTERIZE, ANDROID_CONTROL_EFFECT_MODE_AQUA});
    }
    m.Set(ANDROID_CONTROL_AVAILABLE_EFFECTS, effects);
    std::vector<uint8_t> modes = {ANDROID_CONTROL_MODE_AUTO};
    if (post_processing_.has_value()) modes.push_back(ANDROID_CONTROL_MODE_OFF);
    if (has_face_detection() || has_isp()) modes.push_back(ANDROID_CONTROL_MODE_USE_SCENE_MODE);
    m.Set(ANDROID_CONTROL_AVAILABLE_MODES, modes);
    // DISABLED is only listed when there is no other one.
    std::vector<uint8_t> scene_modes;
    if (has_face_detection()) {
        scene_modes.push_back(ANDROID_CONTROL_SCENE_MODE_FACE_PRIORITY);
    }
    if (has_isp()) {
        if (candidate_.sensor_exposure.has_value()) {
            scene_modes.push_back(ANDROID_CONTROL_SCENE_MODE_ACTION);
        }
        scene_modes.insert(scene_modes.end(), {ANDROID_CONTROL_SCENE_MODE_PORTRAIT,
                                               ANDROID_CONTROL_SCENE_MODE_LANDSCAPE,
                                               ANDROID_CONTROL_SCENE_MODE_NIGHT,
                                               ANDROID_CONTROL_SCENE_MODE_HDR,
                                               ANDROID_CONTROL_SCENE_MODE_SUNSET,
                                               ANDROID_CONTROL_SCENE_MODE_CANDLELIGHT});
    }
    if (scene_modes.empty()) scene_modes.push_back(ANDROID_CONTROL_SCENE_MODE_DISABLED);
    m.Set(ANDROID_CONTROL_AVAILABLE_SCENE_MODES, scene_modes);
    // The images need a hardware ISP: the software ISP has no time to spare, and
    // less for all of the field of view.
    std::vector<uint8_t> stabilization_modes = {ANDROID_CONTROL_VIDEO_STABILIZATION_MODE_OFF};
    if (candidate_.gyroscope && candidate_.pipeline != nullptr &&
        !candidate_.pipeline->isp_paths.empty() && tuning.has_value() &&
        tuning->lens.has_value() && tuning->gyro_offset_ns.has_value()) {
        stabilization_ = Stabilization{.focal_length = focal_length_ / physical_width,
                                       .gyro_offset_ns = *tuning->gyro_offset_ns};
        stabilization_modes.push_back(ANDROID_CONTROL_VIDEO_STABILIZATION_MODE_ON);
        // The images are larger with it.
        m.SetI32(ANDROID_REQUEST_AVAILABLE_SESSION_KEYS, ANDROID_CONTROL_VIDEO_STABILIZATION_MODE);
    }
    m.Set(ANDROID_CONTROL_AVAILABLE_VIDEO_STABILIZATION_MODES, stabilization_modes);
    awb_modes_ = {ANDROID_CONTROL_AWB_MODE_AUTO};
    if (has_isp() && tuning.has_value() && tuning->white_locus.size() >= 2) {
        awb_modes_.insert(awb_modes_.end(),
                          {ANDROID_CONTROL_AWB_MODE_INCANDESCENT,
                           ANDROID_CONTROL_AWB_MODE_FLUORESCENT,
                           ANDROID_CONTROL_AWB_MODE_WARM_FLUORESCENT,
                           ANDROID_CONTROL_AWB_MODE_DAYLIGHT,
                           ANDROID_CONTROL_AWB_MODE_CLOUDY_DAYLIGHT,
                           ANDROID_CONTROL_AWB_MODE_SHADE});
    }
    if (post_processing_.has_value()) {
        awb_modes_.insert(awb_modes_.begin(), ANDROID_CONTROL_AWB_MODE_OFF);
    }
    m.Set(ANDROID_CONTROL_AWB_AVAILABLE_MODES, awb_modes_);
    m.SetU8(ANDROID_CONTROL_AWB_LOCK_AVAILABLE, ANDROID_CONTROL_AWB_LOCK_AVAILABLE_TRUE);
    // AE, AWB, AF.
    m.Set(ANDROID_CONTROL_MAX_REGIONS,
          std::vector<int32_t>{has_isp() ? 1 : 0, 0, has_lens() ? 1 : 0});
    m.Set(ANDROID_CONTROL_ZOOM_RATIO_RANGE, std::vector<float>{1.0f, max_zoom_});

    // android.edge, android.hotPixel, android.noiseReduction, android.shading,
    // android.tonemap
    m.Set(ANDROID_EDGE_AVAILABLE_EDGE_MODES,
          step_modes(ANDROID_EDGE_MODE_OFF, ANDROID_EDGE_MODE_FAST,
                     ANDROID_EDGE_MODE_HIGH_QUALITY));
    m.Set(ANDROID_HOT_PIXEL_AVAILABLE_HOT_PIXEL_MODES,
          step_modes(ANDROID_HOT_PIXEL_MODE_OFF, ANDROID_HOT_PIXEL_MODE_FAST,
                     ANDROID_HOT_PIXEL_MODE_HIGH_QUALITY));
    m.Set(ANDROID_NOISE_REDUCTION_AVAILABLE_NOISE_REDUCTION_MODES,
          step_modes(ANDROID_NOISE_REDUCTION_MODE_OFF, ANDROID_NOISE_REDUCTION_MODE_FAST,
                     ANDROID_NOISE_REDUCTION_MODE_HIGH_QUALITY));
    m.Set(ANDROID_SHADING_AVAILABLE_MODES,
          step_modes(ANDROID_SHADING_MODE_OFF, ANDROID_SHADING_MODE_FAST,
                     ANDROID_SHADING_MODE_HIGH_QUALITY));
    if (post_processing_.has_value()) {
        m.Set(ANDROID_TONEMAP_AVAILABLE_TONE_MAP_MODES,
              std::vector<uint8_t>{ANDROID_TONEMAP_MODE_CONTRAST_CURVE, ANDROID_TONEMAP_MODE_FAST,
                                   ANDROID_TONEMAP_MODE_HIGH_QUALITY,
                                   ANDROID_TONEMAP_MODE_GAMMA_VALUE,
                                   ANDROID_TONEMAP_MODE_PRESET_CURVE});
        m.SetI32(ANDROID_TONEMAP_MAX_CURVE_POINTS, kMaxCurvePoints);
    }

    // android.flash: LEDs at torch brightness, also for flash captures.
    m.SetU8(ANDROID_FLASH_INFO_AVAILABLE,
            has_flash() ? ANDROID_FLASH_INFO_AVAILABLE_TRUE : ANDROID_FLASH_INFO_AVAILABLE_FALSE);
    if (flash_levels_ > 1) {
        // Torch strength control.
        m.SetI32(ANDROID_FLASH_INFO_STRENGTH_MAXIMUM_LEVEL, flash_levels_);
        m.SetI32(ANDROID_FLASH_INFO_STRENGTH_DEFAULT_LEVEL, flash_levels_);
    }

    // android.info
    m.SetU8(ANDROID_INFO_SUPPORTED_HARDWARE_LEVEL,
            internal() ? ANDROID_INFO_SUPPORTED_HARDWARE_LEVEL_LIMITED
                       : ANDROID_INFO_SUPPORTED_HARDWARE_LEVEL_EXTERNAL);

    // android.jpeg
    m.Set(ANDROID_JPEG_AVAILABLE_THUMBNAIL_SIZES,
          std::vector<int32_t>(std::begin(kThumbnailSizes), std::end(kThumbnailSizes)));
    m.SetI32(ANDROID_JPEG_MAX_SIZE, jpeg_max_size_);

    // android.lens
    m.SetU8(ANDROID_LENS_FACING, !internal() ? ANDROID_LENS_FACING_EXTERNAL
                                 : candidate_.facing == Facing::kFront ? ANDROID_LENS_FACING_FRONT
                                                                       : ANDROID_LENS_FACING_BACK);
    m.Set(ANDROID_LENS_INFO_AVAILABLE_APERTURES, std::vector<float>{aperture_});
    m.Set(ANDROID_LENS_INFO_AVAILABLE_FILTER_DENSITIES, std::vector<float>{0.0f});
    m.Set(ANDROID_LENS_INFO_AVAILABLE_FOCAL_LENGTHS, std::vector<float>{focal_length_});
    m.Set(ANDROID_LENS_INFO_AVAILABLE_OPTICAL_STABILIZATION,
          std::vector<uint8_t>{ANDROID_LENS_OPTICAL_STABILIZATION_MODE_OFF});
    m.SetU8(ANDROID_LENS_INFO_FOCUS_DISTANCE_CALIBRATION,
            ANDROID_LENS_INFO_FOCUS_DISTANCE_CALIBRATION_UNCALIBRATED);
    if (has_lens()) {
        // Nominal: the lens positions are not calibrated to distances.
        m.SetFloat(ANDROID_LENS_INFO_HYPERFOCAL_DISTANCE, kHyperfocalDiopters);
        m.SetFloat(ANDROID_LENS_INFO_MINIMUM_FOCUS_DISTANCE, Autofocus::kMacroDiopters);
    } else {
        // Fixed focus.
        m.SetFloat(ANDROID_LENS_INFO_HYPERFOCAL_DISTANCE, 0.0f);
        m.SetFloat(ANDROID_LENS_INFO_MINIMUM_FOCUS_DISTANCE, 0.0f);
    }

    // android.request
    std::vector<uint8_t> capabilities = {ANDROID_REQUEST_AVAILABLE_CAPABILITIES_BACKWARD_COMPATIBLE};
    if (raw_output_.has_value()) capabilities.push_back(ANDROID_REQUEST_AVAILABLE_CAPABILITIES_RAW);
    if (has_manual_exposure()) {
        capabilities.push_back(ANDROID_REQUEST_AVAILABLE_CAPABILITIES_MANUAL_SENSOR);
        capabilities.push_back(ANDROID_REQUEST_AVAILABLE_CAPABILITIES_READ_SENSOR_SETTINGS);
    }
    if (post_processing_.has_value()) {
        capabilities.push_back(ANDROID_REQUEST_AVAILABLE_CAPABILITIES_MANUAL_POST_PROCESSING);
    }
    if (!high_speed_outputs_.empty()) {
        capabilities.push_back(
                ANDROID_REQUEST_AVAILABLE_CAPABILITIES_CONSTRAINED_HIGH_SPEED_VIDEO);
    }
    m.Set(ANDROID_REQUEST_AVAILABLE_CAPABILITIES, capabilities);
    m.SetI32(ANDROID_REQUEST_MAX_NUM_INPUT_STREAMS, 0);
    m.Set(ANDROID_REQUEST_MAX_NUM_OUTPUT_STREAMS,
          std::vector<int32_t>{raw_output_.has_value() ? kMaxRawStreams : 0, kMaxProcessedStreams,
                               kMaxStallingStreams});
    m.SetI32(ANDROID_REQUEST_PARTIAL_RESULT_COUNT, 1);
    m.SetU8(ANDROID_REQUEST_PIPELINE_MAX_DEPTH, kPipelineMaxDepth);
    std::vector<int32_t> request_keys = kRequestKeys;
    if (has_isp()) {
        request_keys.push_back(ANDROID_CONTROL_AE_REGIONS);
        request_keys.push_back(ANDROID_CONTROL_POST_RAW_SENSITIVITY_BOOST);
    }
    if (has_manual_exposure()) {
        request_keys.insert(request_keys.end(),
                            {ANDROID_BLACK_LEVEL_LOCK, ANDROID_SENSOR_EXPOSURE_TIME,
                             ANDROID_SENSOR_FRAME_DURATION, ANDROID_SENSOR_SENSITIVITY});
    }
    if (has_lens()) {
        request_keys.push_back(ANDROID_CONTROL_AF_REGIONS);
        request_keys.push_back(ANDROID_LENS_FOCUS_DISTANCE);
    }
    if (post_processing_.has_value()) {
        request_keys.insert(request_keys.end(),
                            {ANDROID_COLOR_CORRECTION_GAINS, ANDROID_COLOR_CORRECTION_MODE,
                             ANDROID_COLOR_CORRECTION_TRANSFORM, ANDROID_SHADING_MODE,
                             ANDROID_TONEMAP_CURVE_BLUE, ANDROID_TONEMAP_CURVE_GREEN,
                             ANDROID_TONEMAP_CURVE_RED, ANDROID_TONEMAP_GAMMA,
                             ANDROID_TONEMAP_MODE, ANDROID_TONEMAP_PRESET_CURVE});
    }
    m.Set(ANDROID_REQUEST_AVAILABLE_REQUEST_KEYS, request_keys);
    std::vector<int32_t> result_keys = request_keys;
    result_keys.insert(result_keys.end(), kResultOnlyKeys.begin(), kResultOnlyKeys.end());
    if (has_isp()) {
        result_keys.push_back(ANDROID_CONTROL_LOW_LIGHT_BOOST_STATE);
    }
    if (has_face_detection()) {
        result_keys.insert(result_keys.end(),
                           {ANDROID_STATISTICS_FACE_RECTANGLES, ANDROID_STATISTICS_FACE_SCORES});
    }
    if (raw_output_.has_value()) {
        result_keys.insert(result_keys.end(),
                           {ANDROID_SENSOR_GREEN_SPLIT, ANDROID_SENSOR_NEUTRAL_COLOR_POINT,
                            ANDROID_SENSOR_NOISE_PROFILE});
        if (!raw_output_->shading_map.empty()) {
            result_keys.push_back(ANDROID_STATISTICS_LENS_SHADING_MAP);
        }
    }
    m.Set(ANDROID_REQUEST_AVAILABLE_RESULT_KEYS, result_keys);

    // android.scaler
    m.SetFloat(ANDROID_SCALER_AVAILABLE_MAX_DIGITAL_ZOOM, max_zoom_);
    m.SetU8(ANDROID_SCALER_CROPPING_TYPE, ANDROID_SCALER_CROPPING_TYPE_CENTER_ONLY);
    std::vector<int32_t> configurations;
    std::vector<int64_t> min_durations;
    std::vector<int64_t> stall_durations;
    std::vector<PixelFormat> formats = {PixelFormat::IMPLEMENTATION_DEFINED,
                                        PixelFormat::YCBCR_420_888, PixelFormat::BLOB};
    if (candidate_.advertise_rgb) formats.push_back(PixelFormat::RGBA_8888);
    for (const auto& output : planner_.OutputSizes()) {
        for (const PixelFormat format : formats) {
            const auto f = static_cast<int32_t>(format);
            configurations.insert(configurations.end(),
                                  {f, output.size.width, output.size.height,
                                   ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT});
            min_durations.insert(min_durations.end(), {f, output.size.width, output.size.height,
                                                       output.min_frame_duration_ns});
            const int64_t stall =
                    format == PixelFormat::BLOB ? output.size.Area() * kJpegStallNsPerPixel : 0;
            stall_durations.insert(stall_durations.end(),
                                   {f, output.size.width, output.size.height, stall});
        }
    }
    if (raw_output_.has_value()) {
        const auto f = static_cast<int32_t>(PixelFormat::RAW16);
        const Size& size = raw_output_->size;
        const auto output = std::find_if(planner_.Modes().begin(), planner_.Modes().end(),
                                         [&](const CaptureMode& mode) { return mode.size == size; });
        configurations.insert(configurations.end(),
                              {f, size.width, size.height,
                               ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT});
        min_durations.insert(min_durations.end(),
                             {f, size.width, size.height, output->MinFrameDurationNs()});
        stall_durations.insert(stall_durations.end(), {f, size.width, size.height, kRawStallNs});
    }
    m.Set(ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS, configurations);
    m.Set(ANDROID_SCALER_AVAILABLE_MIN_FRAME_DURATIONS, min_durations);
    m.Set(ANDROID_SCALER_AVAILABLE_STALL_DURATIONS, stall_durations);

    // android.sensor
    const std::vector<int32_t> active_array = {0, 0, array.width, array.height};
    m.Set(ANDROID_SENSOR_INFO_ACTIVE_ARRAY_SIZE, active_array);
    m.Set(ANDROID_SENSOR_INFO_PRE_CORRECTION_ACTIVE_ARRAY_SIZE, active_array);
    m.Set(ANDROID_SENSOR_INFO_PIXEL_ARRAY_SIZE, std::vector<int32_t>{array.width, array.height});
    m.Set(ANDROID_SENSOR_INFO_PHYSICAL_SIZE, std::vector<float>{physical_width, physical_height});
    m.SetI64(ANDROID_SENSOR_INFO_MAX_FRAME_DURATION, max_frame_duration_ns);
    if (has_manual_exposure()) {
        m.Set(ANDROID_SENSOR_INFO_EXPOSURE_TIME_RANGE,
              std::vector<int64_t>{(*exposure_time_range_)[0], (*exposure_time_range_)[1]});
        m.Set(ANDROID_SENSOR_INFO_SENSITIVITY_RANGE,
              std::vector<int32_t>{(*sensitivity_range_)[0], (*sensitivity_range_)[1]});
        m.SetI32(ANDROID_SENSOR_MAX_ANALOG_SENSITIVITY, (*sensitivity_range_)[1]);
    }
    // Timestamps are converted to CLOCK_BOOTTIME.
    m.SetU8(ANDROID_SENSOR_INFO_TIMESTAMP_SOURCE, ANDROID_SENSOR_INFO_TIMESTAMP_SOURCE_REALTIME);
    m.SetI32(ANDROID_SENSOR_ORIENTATION, internal() ? candidate_.rotation : 0);
    // SOLID_COLOR and BLACK let the framework mute the camera (sensor
    // privacy) by having the HAL output black frames.
    m.Set(ANDROID_SENSOR_AVAILABLE_TEST_PATTERN_MODES,
          std::vector<int32_t>{ANDROID_SENSOR_TEST_PATTERN_MODE_OFF,
                               ANDROID_SENSOR_TEST_PATTERN_MODE_SOLID_COLOR,
                               ANDROID_SENSOR_TEST_PATTERN_MODE_BLACK});
    m.SetU8(ANDROID_SENSOR_READOUT_TIMESTAMP, ANDROID_SENSOR_READOUT_TIMESTAMP_NOT_SUPPORTED);

    // android.statistics
    m.Set(ANDROID_STATISTICS_INFO_AVAILABLE_FACE_DETECT_MODES,
          has_face_detection() ? std::vector<uint8_t>{ANDROID_STATISTICS_FACE_DETECT_MODE_OFF,
                                                      ANDROID_STATISTICS_FACE_DETECT_MODE_SIMPLE}
                               : std::vector<uint8_t>{ANDROID_STATISTICS_FACE_DETECT_MODE_OFF});
    m.Set(ANDROID_STATISTICS_INFO_AVAILABLE_HOT_PIXEL_MAP_MODES,
          std::vector<uint8_t>{ANDROID_STATISTICS_HOT_PIXEL_MAP_MODE_OFF});
    m.Set(ANDROID_STATISTICS_INFO_AVAILABLE_LENS_SHADING_MAP_MODES,
          raw_output_.has_value() && !raw_output_->shading_map.empty()
                  ? std::vector<uint8_t>{ANDROID_STATISTICS_LENS_SHADING_MAP_MODE_OFF,
                                         ANDROID_STATISTICS_LENS_SHADING_MAP_MODE_ON}
                  : std::vector<uint8_t>{ANDROID_STATISTICS_LENS_SHADING_MAP_MODE_OFF});
    m.SetI32(ANDROID_STATISTICS_INFO_MAX_FACE_COUNT,
             has_face_detection() ? static_cast<int32_t>(FaceTracker::kMaxFaces) : 0);

    // android.sync
    m.SetI32(ANDROID_SYNC_MAX_LATENCY, has_manual_exposure()
                                               ? ANDROID_SYNC_MAX_LATENCY_PER_FRAME_CONTROL
                                               : ANDROID_SYNC_MAX_LATENCY_UNKNOWN);

    // Every key set above, and this one.
    std::vector<int32_t> keys = m.Tags();
    keys.push_back(ANDROID_REQUEST_AVAILABLE_CHARACTERISTICS_KEYS);
    m.Set(ANDROID_REQUEST_AVAILABLE_CHARACTERISTICS_KEYS, keys);

    LOG(INFO) << candidate_.key << ": " << planner_.OutputSizes().size()
              << " output size(s), largest " << array.width << "x" << array.height << ", "
              << fps_ranges_.size() << " fps range(s)";
}

void CameraDescription::BuildRawOutput(const IspTuning& tuning) {
    const Size size = planner_.MaxSize();
    std::optional<BayerFormat> format;
    for (const auto& mode : planner_.Modes()) {
        if (mode.size != size) continue;
        // Any other format could be captured in place of the raw one.
        format = GetBayerFormat(mode.fourcc);
        if (!format.has_value()) return;
    }
    const auto color = BuildRawColor(tuning);
    const auto black_level = candidate_.properties.black_level.has_value()
                                     ? candidate_.properties.black_level
                                     : tuning.black_level;
    if (!format.has_value() || !color.has_value() || !black_level.has_value() ||
        size.width % 2 != 0 || size.height % 2 != 0) {
        return;
    }
    raw_output_ = RawOutput{.size = size,
                            .format = *format,
                            .black_level = *black_level,
                            .noise = tuning.noise};

    const auto rationals = [](const std::array<double, 9>& matrix) {
        std::vector<camera_metadata_rational_t> values;
        for (const double value : matrix) {
            values.push_back({static_cast<int32_t>(std::lround(value * 10'000)), 10'000});
        }
        return values;
    };
    Metadata& m = characteristics_;
    m.SetU8(ANDROID_SENSOR_INFO_COLOR_FILTER_ARRANGEMENT, ColorFilterArrangement(*format));
    m.SetI32(ANDROID_SENSOR_INFO_WHITE_LEVEL, (1 << format->bits) - 1);
    m.Set(ANDROID_SENSOR_BLACK_LEVEL_PATTERN, std::vector<int32_t>(4, *black_level));
    m.SetU8(ANDROID_SENSOR_REFERENCE_ILLUMINANT1, ANDROID_SENSOR_REFERENCE_ILLUMINANT1_D65);
    m.Set(ANDROID_SENSOR_CALIBRATION_TRANSFORM1, rationals({1, 0, 0, 0, 1, 0, 0, 0, 1}));
    m.Set(ANDROID_SENSOR_COLOR_TRANSFORM1, rationals(color->color_transform));
    m.Set(ANDROID_SENSOR_FORWARD_MATRIX1, rationals(color->forward_matrix));
    if (tuning.lens_shading.has_value()) {
        raw_output_->shading_map = LensShadingMap(*tuning.lens_shading, *format);
        m.Set(ANDROID_LENS_INFO_SHADING_MAP_SIZE,
              std::vector<int32_t>{tuning.lens_shading->columns, tuning.lens_shading->rows});
    }
}

std::optional<CaptureMode> CameraDescription::PlanStreams(const device::StreamConfiguration& config,
                                                          std::string* why) const {
    using device::StreamConfigurationMode;
    using device::StreamRotation;
    using device::StreamType;
    using metadata::RequestAvailableColorSpaceProfilesMap;
    using metadata::RequestAvailableDynamicRangeProfilesMap;
    using metadata::ScalerAvailableStreamUseCases;
    using metadata::SensorPixelMode;

    if (config.operationMode != StreamConfigurationMode::NORMAL_MODE &&
        (config.operationMode != StreamConfigurationMode::CONSTRAINED_HIGH_SPEED_MODE ||
         high_speed_outputs_.empty())) {
        *why = "unsupported operation mode " + toString(config.operationMode);
        return std::nullopt;
    }
    if (config.streams.empty()) {
        *why = "no streams";
        return std::nullopt;
    }

    int raw = 0;
    int processed = 0;
    int stalling = 0;
    std::vector<Size> sizes;
    // Lenses with streams of their own.
    std::set<size_t> physical;
    for (const auto& stream : config.streams) {
        const std::string what = StringPrintf("stream %d (%dx%d %s)", stream.id, stream.width,
                                              stream.height, toString(stream.format).c_str());
        if (stream.streamType != StreamType::OUTPUT) {
            *why = what + ": input streams are not supported";
            return std::nullopt;
        }
        if (stream.rotation != StreamRotation::ROTATION_0) {
            *why = what + ": rotation is not supported";
            return std::nullopt;
        }
        const CameraDescription* camera = this;
        if (!stream.physicalCameraId.empty()) {
            const auto lens = lenses_ != nullptr ? lenses_->Find(stream.physicalCameraId)
                                                 : std::nullopt;
            if (!lens.has_value() || stream.format == PixelFormat::RAW16) {
                *why = what + ": no camera " + stream.physicalCameraId + " for it";
                return std::nullopt;
            }
            camera = (*lenses_)[*lens].description.get();
            physical.insert(*lens);
        }
        for (const auto mode : stream.sensorPixelModesUsed) {
            if (mode != SensorPixelMode::ANDROID_SENSOR_PIXEL_MODE_DEFAULT) {
                *why = what + ": unsupported sensor pixel mode";
                return std::nullopt;
            }
        }
        if (stream.dynamicRangeProfile !=
            RequestAvailableDynamicRangeProfilesMap::
                    ANDROID_REQUEST_AVAILABLE_DYNAMIC_RANGE_PROFILES_MAP_STANDARD) {
            *why = what + ": unsupported dynamic range profile";
            return std::nullopt;
        }
        if (stream.useCase !=
            ScalerAvailableStreamUseCases::ANDROID_SCALER_AVAILABLE_STREAM_USE_CASES_DEFAULT) {
            *why = what + ": unsupported stream use case";
            return std::nullopt;
        }
        if (stream.colorSpace !=
                    static_cast<int32_t>(
                            RequestAvailableColorSpaceProfilesMap::
                                    ANDROID_REQUEST_AVAILABLE_COLOR_SPACE_PROFILES_MAP_UNSPECIFIED) &&
            stream.colorSpace !=
                    static_cast<int32_t>(
                            RequestAvailableColorSpaceProfilesMap::
                                    ANDROID_REQUEST_AVAILABLE_COLOR_SPACE_PROFILES_MAP_SRGB)) {
            *why = what + ": unsupported color space";
            return std::nullopt;
        }

        switch (stream.format) {
            case PixelFormat::BLOB:
                if (!IsJpegDataspace(stream.dataSpace)) {
                    *why = what + ": unsupported data space " + toString(stream.dataSpace);
                    return std::nullopt;
                }
                ++stalling;
                break;
            case PixelFormat::IMPLEMENTATION_DEFINED:
            case PixelFormat::YCBCR_420_888:
                ++processed;
                break;
            case PixelFormat::RGBA_8888:
                if (!candidate_.advertise_rgb) {
                    *why = what + ": unsupported format";
                    return std::nullopt;
                }
                ++processed;
                break;
            case PixelFormat::RAW16:
                if (!raw_output_.has_value() ||
                    raw_output_->size != Size{stream.width, stream.height}) {
                    *why = what + ": unsupported raw output";
                    return std::nullopt;
                }
                ++raw;
                sizes.push_back(raw_output_->size);
                continue;
            default:
                *why = what + ": unsupported format";
                return std::nullopt;
        }

        const Size size = {stream.width, stream.height};
        if (!camera->planner_.IsOutputSize(size)) {
            *why = what + ": unsupported size";
            return std::nullopt;
        }
        // Whatever this one can not capture is enlarged.
        const Size largest = active_array();
        sizes.push_back({std::min(size.width, largest.width),
                         std::min(size.height, largest.height)});
    }
    if (physical.size() > 2) {
        *why = "streams of more than two physical cameras";
        return std::nullopt;
    }
    if (raw > kMaxRawStreams || processed > kMaxProcessedStreams ||
        stalling > kMaxStallingStreams) {
        *why = StringPrintf("too many streams: %d raw, %d processed, %d stalling", raw, processed,
                            stalling);
        return std::nullopt;
    }

    if (config.operationMode == StreamConfigurationMode::CONSTRAINED_HIGH_SPEED_MODE) {
        return PlanHighSpeedStreams(config, why);
    }

    auto mode = (raw > 0 || stalling > 0) ? planner_.Plan(sizes) : planner_.PlanPreview(sizes);
    if (!mode.has_value()) *why = "no capture mode covers all streams";
    return mode;
}

bool CameraDescription::SupportsConcurrentStreams() const {
    // Apps expect a size when the camera has a larger one.
    for (const Size& size : {kMaxConcurrentSize, Size{1280, 720}}) {
        if (active_array().Area() >= size.Area() && !planner_.IsOutputSize(size)) return false;
    }
    return true;
}

bool CameraDescription::PlanConcurrentStreams(const device::StreamConfiguration& config,
                                              std::string* why) const {
    int streams = 0;
    for (const auto& stream : config.streams) {
        if (stream.format == PixelFormat::BLOB) continue;
        ++streams;
        if (Size{stream.width, stream.height}.Area() > kMaxConcurrentSize.Area()) {
            *why = StringPrintf("stream %d is larger than %dx%d", stream.id,
                                kMaxConcurrentSize.width, kMaxConcurrentSize.height);
            return false;
        }
    }
    if (streams > 2) {
        *why = "more than two processed streams";
        return false;
    }
    return PlanStreams(config, why).has_value();
}

std::optional<CaptureMode> CameraDescription::PlanHighSpeedStreams(
        const device::StreamConfiguration& config, std::string* why) const {
    if (config.streams.size() > kMaxHighSpeedStreams) {
        *why = "too many streams for high speed";
        return std::nullopt;
    }
    const Size size = {config.streams.front().width, config.streams.front().height};
    for (const auto& stream : config.streams) {
        if (stream.format != PixelFormat::IMPLEMENTATION_DEFINED) {
            *why = StringPrintf("stream %d: unsupported format for high speed", stream.id);
            return std::nullopt;
        }
        if (Size{stream.width, stream.height} != size) {
            *why = "high speed streams differ in size";
            return std::nullopt;
        }
    }
    const auto output =
            std::find_if(high_speed_outputs_.begin(), high_speed_outputs_.end(),
                         [&](const HighSpeedOutput& offered) { return offered.size == size; });
    if (output == high_speed_outputs_.end()) {
        *why = StringPrintf("no high speed video of %dx%d", size.width, size.height);
        return std::nullopt;
    }
    return planner_.PlanHighSpeed(*output);
}

}  // namespace aidl::android::hardware::camera::mainline
