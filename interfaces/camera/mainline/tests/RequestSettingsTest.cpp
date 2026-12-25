/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#include <linux/videodev2.h>

#include <cstdio>
#include <fstream>

#include <gtest/gtest.h>
#include <system/camera_metadata.h>

#include "session/RequestSettings.h"
#include "device/RequestTemplates.h"

namespace aidl::android::hardware::camera::mainline {
namespace {

std::shared_ptr<const CameraDescription> Webcam() {
    CameraCandidate candidate;
    candidate.key = "/sys/devices/test";
    FormatDescription format;
    format.fourcc = V4L2_PIX_FMT_YUYV;
    format.sizes = {{1920, 1080, {{1, 30}, {1, 15}}}, {640, 480, {{1, 60}, {1, 30}}}};
    candidate.formats = {format};
    return CameraDescription::Create(candidate);
}

std::shared_ptr<const CameraDescription> IspCamera() {
    CameraCandidate candidate;
    candidate.key = "/sys/devices/isp";
    FormatDescription format;
    format.fourcc = V4L2_PIX_FMT_SGRBG10P;
    format.sizes = {{2880, 2154, {{1, 30}}}};
    candidate.formats = {format};
    candidate.internal = true;
    return CameraDescription::Create(candidate);
}

TEST(ParseSettingsTest, Defaults) {
    auto description = Webcam();
    ASSERT_NE(description, nullptr);
    const RequestSettings parsed = ParseSettings(Metadata(), *description);
    EXPECT_EQ(parsed.region, (Rect{0, 0, 1920, 1080}));
    EXPECT_EQ(parsed.result_zoom_ratio, 1.0f);
    EXPECT_FALSE(parsed.ae_lock);
    EXPECT_FALSE(parsed.awb_lock);
    EXPECT_FALSE(parsed.black);
    EXPECT_EQ(parsed.fps_range, (std::array<int32_t, 2>{15, 30}));
}

TEST(ParseSettingsTest, Faces) {
    Metadata settings;
    settings.SetU8(ANDROID_STATISTICS_FACE_DETECT_MODE, ANDROID_STATISTICS_FACE_DETECT_MODE_SIMPLE);
    settings.SetU8(ANDROID_CONTROL_SCENE_MODE, ANDROID_CONTROL_SCENE_MODE_FACE_PRIORITY);
    settings.SetU8(ANDROID_CONTROL_MODE, ANDROID_CONTROL_MODE_USE_SCENE_MODE);
    // Not every camera does it.
    EXPECT_FALSE(ParseSettings(settings, *Webcam()).face_detection);
    EXPECT_FALSE(ParseSettings(settings, *Webcam()).face_priority);

    CameraCandidate candidate = Webcam()->candidate();
    candidate.face_detection = true;
    const auto description = CameraDescription::Create(candidate);
    ASSERT_NE(description, nullptr);
    RequestSettings parsed = ParseSettings(settings, *description);
    EXPECT_TRUE(parsed.face_detection);
    EXPECT_TRUE(parsed.face_priority);
    EXPECT_EQ(parsed.ae_mode, ANDROID_CONTROL_AE_MODE_ON);
    EXPECT_EQ(BuildResult(settings, parsed, 1, 1).GetU8(ANDROID_STATISTICS_FACE_DETECT_MODE),
              ANDROID_STATISTICS_FACE_DETECT_MODE_SIMPLE);

    // The scene mode only counts in its control mode.
    settings.SetU8(ANDROID_CONTROL_MODE, ANDROID_CONTROL_MODE_AUTO);
    EXPECT_FALSE(ParseSettings(settings, *description).face_priority);
    // One there is not.
    settings.SetU8(ANDROID_STATISTICS_FACE_DETECT_MODE, ANDROID_STATISTICS_FACE_DETECT_MODE_FULL);
    parsed = ParseSettings(settings, *description);
    EXPECT_FALSE(parsed.face_detection);
    EXPECT_EQ(BuildResult(settings, parsed, 1, 1).GetU8(ANDROID_STATISTICS_FACE_DETECT_MODE),
              ANDROID_STATISTICS_FACE_DETECT_MODE_OFF);
    EXPECT_FALSE(ParseSettings(HighSpeedSettings(settings, *description), *description)
                         .face_detection);
}

TEST(ParseSettingsTest, FpsRange) {
    auto description = Webcam();
    ASSERT_NE(description, nullptr);
    Metadata settings;
    settings.Set(ANDROID_CONTROL_AE_TARGET_FPS_RANGE, std::vector<int32_t>{60, 60});
    EXPECT_EQ(ParseSettings(settings, *description).fps_range, (std::array<int32_t, 2>{60, 60}));
    // Not an available range: the default one.
    settings.Set(ANDROID_CONTROL_AE_TARGET_FPS_RANGE, std::vector<int32_t>{24, 24});
    EXPECT_EQ(ParseSettings(settings, *description).fps_range, (std::array<int32_t, 2>{15, 30}));
}

TEST(ParseSettingsTest, HighSpeed) {
    const std::vector<HighSpeedOutput> high_speed = {{{1280, 720}, 120}, {{1280, 720}, 240}};
    auto description = IspCamera();
    ASSERT_NE(description, nullptr);
    Metadata settings;
    const auto parse = [&](int32_t min, int32_t max) {
        settings.Set(ANDROID_CONTROL_AE_TARGET_FPS_RANGE, std::vector<int32_t>{min, max});
        return ParseSettings(settings, *description, high_speed);
    };
    RequestSettings parsed = parse(240, 240);
    EXPECT_EQ(parsed.fps_range, (std::array<int32_t, 2>{240, 240}));
    EXPECT_EQ(parsed.min_frame_rate, 240);
    EXPECT_EQ(parsed.frame_step, 1);
    // The preview is exposed like the video.
    parsed = parse(30, 240);
    EXPECT_EQ(parsed.fps_range, (std::array<int32_t, 2>{30, 240}));
    EXPECT_EQ(parsed.min_frame_rate, 240);
    EXPECT_EQ(parsed.frame_step, 8);
    parsed = parse(30, 30);
    EXPECT_EQ(parsed.fps_range, (std::array<int32_t, 2>{30, 120}));
    EXPECT_EQ(parsed.frame_step, 4);

    // Only for high speed sessions.
    settings.Set(ANDROID_CONTROL_AE_TARGET_FPS_RANGE, std::vector<int32_t>{120, 120});
    parsed = ParseSettings(settings, *description);
    EXPECT_EQ(parsed.fps_range[1], 30);
    EXPECT_EQ(parsed.min_frame_rate, parsed.fps_range[0]);
    EXPECT_EQ(parsed.frame_step, 1);
}

TEST(HighSpeedSettingsTest, Automatic) {
    Metadata settings;
    settings.SetU8(ANDROID_CONTROL_MODE, ANDROID_CONTROL_MODE_OFF);
    settings.SetU8(ANDROID_CONTROL_AE_MODE, ANDROID_CONTROL_AE_MODE_OFF);
    settings.SetU8(ANDROID_CONTROL_AWB_MODE, ANDROID_CONTROL_AWB_MODE_SHADE);
    settings.SetU8(ANDROID_CONTROL_AE_LOCK, ANDROID_CONTROL_AE_LOCK_ON);
    const Metadata result = HighSpeedSettings(settings, *IspCamera());
    EXPECT_EQ(result.GetU8(ANDROID_CONTROL_MODE), ANDROID_CONTROL_MODE_AUTO);
    EXPECT_EQ(result.GetU8(ANDROID_CONTROL_AE_MODE), ANDROID_CONTROL_AE_MODE_ON);
    EXPECT_EQ(result.GetU8(ANDROID_CONTROL_AWB_MODE), ANDROID_CONTROL_AWB_MODE_AUTO);
    EXPECT_EQ(result.GetU8(ANDROID_CONTROL_AE_LOCK), ANDROID_CONTROL_AE_LOCK_ON);
    // Without a lens or post-processing controls.
    EXPECT_FALSE(result.GetU8(ANDROID_CONTROL_AF_MODE).has_value());
    EXPECT_FALSE(result.GetU8(ANDROID_TONEMAP_MODE).has_value());
}

TEST(ParseSettingsTest, Antibanding) {
    Metadata settings;
    settings.SetU8(ANDROID_CONTROL_AE_ANTIBANDING_MODE, ANDROID_CONTROL_AE_ANTIBANDING_MODE_60HZ);
    // Only with control over the exposure.
    EXPECT_EQ(ParseSettings(settings, *IspCamera()).mains_hz, 50);

    CameraCandidate candidate = IspCamera()->candidate();
    candidate.sensor_exposure = CameraCandidate::SensorExposureInfo{
            .exposure = {4, 3000, 1, 100},
            .gain = {32, 512, 1, 32},
            .line_ns = 10'000,
    };
    auto description = CameraDescription::Create(candidate);
    ASSERT_NE(description, nullptr);
    EXPECT_EQ(ParseSettings(settings, *description).mains_hz, 60);
    settings.SetU8(ANDROID_CONTROL_AE_ANTIBANDING_MODE, ANDROID_CONTROL_AE_ANTIBANDING_MODE_OFF);
    EXPECT_EQ(ParseSettings(settings, *description).mains_hz, 0);
    EXPECT_EQ(ParseSettings(Metadata(), *description).mains_hz, 50);
}

TEST(ParseSettingsTest, ZoomRatio) {
    auto description = Webcam();
    ASSERT_NE(description, nullptr);
    Metadata settings;
    settings.SetFloat(ANDROID_CONTROL_ZOOM_RATIO, 2.0f);
    settings.Set(ANDROID_SCALER_CROP_REGION, std::vector<int32_t>{100, 100, 200, 200});
    RequestSettings parsed = ParseSettings(settings, *description);
    EXPECT_EQ(parsed.region, (Rect{480, 270, 960, 540}));
    EXPECT_EQ(parsed.result_zoom_ratio, 2.0f);
    // The crop region is reported as the full array when zooming by ratio.
    EXPECT_EQ(parsed.result_crop_region, (std::array<int32_t, 4>{0, 0, 1920, 1080}));

    // Clamped to the maximum.
    settings.SetFloat(ANDROID_CONTROL_ZOOM_RATIO, 100.0f);
    parsed = ParseSettings(settings, *description);
    EXPECT_EQ(parsed.result_zoom_ratio, description->max_zoom());
    EXPECT_EQ(parsed.region.width, 240);
}

TEST(ParseSettingsTest, CropRegion) {
    auto description = Webcam();
    ASSERT_NE(description, nullptr);
    Metadata settings;
    settings.Set(ANDROID_SCALER_CROP_REGION, std::vector<int32_t>{960, 540, 960, 540});
    RequestSettings parsed = ParseSettings(settings, *description);
    EXPECT_EQ(parsed.region, (Rect{960, 540, 960, 540}));
    EXPECT_EQ(parsed.result_crop_region, (std::array<int32_t, 4>{960, 540, 960, 540}));

    // Too small (more than the maximum zoom) and outside the array.
    settings.Set(ANDROID_SCALER_CROP_REGION, std::vector<int32_t>{1900, 1070, 10, 10});
    parsed = ParseSettings(settings, *description);
    EXPECT_EQ(parsed.region, (Rect{1680, 945, 240, 135}));
}

TEST(ParseSettingsTest, LocksAndTestPattern) {
    auto description = Webcam();
    ASSERT_NE(description, nullptr);
    Metadata settings;
    settings.SetU8(ANDROID_CONTROL_AE_LOCK, ANDROID_CONTROL_AE_LOCK_ON);
    settings.SetU8(ANDROID_CONTROL_AWB_LOCK, ANDROID_CONTROL_AWB_LOCK_ON);
    settings.SetI32(ANDROID_SENSOR_TEST_PATTERN_MODE, ANDROID_SENSOR_TEST_PATTERN_MODE_BLACK);
    RequestSettings parsed = ParseSettings(settings, *description);
    EXPECT_TRUE(parsed.ae_lock);
    EXPECT_TRUE(parsed.awb_lock);
    EXPECT_TRUE(parsed.black);

    settings.SetI32(ANDROID_SENSOR_TEST_PATTERN_MODE, ANDROID_SENSOR_TEST_PATTERN_MODE_SOLID_COLOR);
    EXPECT_TRUE(ParseSettings(settings, *description).black);
    settings.SetI32(ANDROID_SENSOR_TEST_PATTERN_MODE, ANDROID_SENSOR_TEST_PATTERN_MODE_OFF);
    EXPECT_FALSE(ParseSettings(settings, *description).black);
}

TEST(ParseSettingsTest, ExposureCompensation) {
    auto webcam = Webcam();
    ASSERT_NE(webcam, nullptr);
    Metadata settings;
    settings.SetI32(ANDROID_CONTROL_AE_EXPOSURE_COMPENSATION, 4);
    EXPECT_EQ(ParseSettings(settings, *webcam).ae_compensation, 0);

    auto isp = IspCamera();
    ASSERT_NE(isp, nullptr);
    EXPECT_EQ(ParseSettings(settings, *isp).ae_compensation, 4);
    settings.SetI32(ANDROID_CONTROL_AE_EXPOSURE_COMPENSATION, 20);
    EXPECT_EQ(ParseSettings(settings, *isp).ae_compensation, 6);
    settings.SetI32(ANDROID_CONTROL_AE_EXPOSURE_COMPENSATION, -20);
    EXPECT_EQ(ParseSettings(settings, *isp).ae_compensation, -6);
    EXPECT_EQ(BuildResult(settings, ParseSettings(settings, *isp), 1, 1)
                      .GetI32(ANDROID_CONTROL_AE_EXPOSURE_COMPENSATION),
              -6);
}

TEST(ParseSettingsTest, AwbMode) {
    auto no_locus = IspCamera();
    ASSERT_NE(no_locus, nullptr);
    Metadata settings;
    settings.SetU8(ANDROID_CONTROL_AWB_MODE, ANDROID_CONTROL_AWB_MODE_DAYLIGHT);
    EXPECT_EQ(ParseSettings(settings, *no_locus).awb_mode, ANDROID_CONTROL_AWB_MODE_AUTO);

    const std::string path = "/tmp/request_settings_awb_test.tuning";
    {
        std::ofstream out(path);
        ASSERT_TRUE(out.is_open());
        out << "awb_locus 0.4703 0.572 0.6002 0.3619 1.2057 0.2243\n";
    }
    CameraCandidate candidate;
    candidate.key = "/sys/devices/isp";
    FormatDescription format;
    format.fourcc = V4L2_PIX_FMT_SGRBG10P;
    format.sizes = {{2880, 2154, {{1, 30}}}};
    candidate.formats = {format};
    candidate.internal = true;
    candidate.properties.tuning = path;
    auto isp = CameraDescription::Create(candidate);
    std::remove(path.c_str());
    ASSERT_NE(isp, nullptr);
    EXPECT_EQ(ParseSettings(settings, *isp).awb_mode, ANDROID_CONTROL_AWB_MODE_DAYLIGHT);
    EXPECT_EQ(BuildResult(settings, ParseSettings(settings, *isp), 1, 1)
                      .GetU8(ANDROID_CONTROL_AWB_MODE),
              ANDROID_CONTROL_AWB_MODE_DAYLIGHT);
    settings.SetU8(ANDROID_CONTROL_AWB_MODE, ANDROID_CONTROL_AWB_MODE_OFF);
    EXPECT_EQ(ParseSettings(settings, *isp).awb_mode, ANDROID_CONTROL_AWB_MODE_AUTO);
}

TEST(ParseSettingsTest, PostProcessing) {
    const std::string path = "/tmp/request_settings_post_test.tuning";
    {
        std::ofstream out(path);
        ASSERT_TRUE(out.is_open());
        out << "black_level 64\nccm 1.5 -0.5 0 0 1 0 0 -0.5 1.5\n"
            << "awb_locus 0.4703 0.572 1.2057 0.2243\n"
            << "lsc_grid 2 2\nlsc_r 1 2 1 2\nlsc_gr 1 2 1 2\nlsc_gb 1 2 1 2\nlsc_b 1 2 1 2\n";
    }
    CameraCandidate candidate;
    candidate.key = "/sys/devices/isp";
    FormatDescription format;
    format.fourcc = V4L2_PIX_FMT_SGRBG10P;
    format.sizes = {{2880, 2154, {{1, 30}}}};
    candidate.formats = {format};
    candidate.internal = true;
    candidate.properties.tuning = path;
    candidate.sensor_exposure = CameraCandidate::SensorExposureInfo{
            .exposure = {4, 3000, 1, 100},
            .gain = {32, 512, 1, 32},
            .line_ns = 15'000,
    };
    auto isp = CameraDescription::Create(candidate);
    std::remove(path.c_str());
    ASSERT_NE(isp, nullptr);
    EXPECT_EQ(ParseSettings(Metadata(), *isp).look.hot_pixel, IspLook::HotPixelMode::kFast);
    const auto preview = BuildRequestTemplate(*isp, device::RequestTemplate::PREVIEW);
    ASSERT_TRUE(preview.has_value());
    EXPECT_EQ(ParseSettings(*preview, *isp).look.hot_pixel, IspLook::HotPixelMode::kFast);
    EXPECT_FALSE(ParseSettings(*preview, *isp).high_quality_still);
    const auto still = BuildRequestTemplate(*isp, device::RequestTemplate::STILL_CAPTURE);
    ASSERT_TRUE(still.has_value());
    EXPECT_EQ(ParseSettings(*still, *isp).look.hot_pixel, IspLook::HotPixelMode::kHighQuality);
    EXPECT_TRUE(ParseSettings(*still, *isp).high_quality_still);
    Metadata hp_off = *preview;
    hp_off.SetU8(ANDROID_HOT_PIXEL_MODE, ANDROID_HOT_PIXEL_MODE_OFF);
    EXPECT_EQ(ParseSettings(hp_off, *isp).look, IspLook{});
    Metadata hp_hq_still = *preview;
    hp_hq_still.SetU8(ANDROID_CONTROL_CAPTURE_INTENT,
                      ANDROID_CONTROL_CAPTURE_INTENT_STILL_CAPTURE);
    hp_hq_still.SetU8(ANDROID_HOT_PIXEL_MODE, ANDROID_HOT_PIXEL_MODE_HIGH_QUALITY);
    EXPECT_TRUE(ParseSettings(hp_hq_still, *isp).high_quality_still);

    Metadata effect = *preview;
    effect.SetU8(ANDROID_CONTROL_EFFECT_MODE, ANDROID_CONTROL_EFFECT_MODE_MONO);
    const auto mono = ParseSettings(effect, *isp).look.ccm;
    ASSERT_TRUE(mono.has_value());
    for (size_t column = 0; column < 3; ++column) {
        EXPECT_FLOAT_EQ((*mono)[column], (*mono)[3 + column]);
        EXPECT_FLOAT_EQ((*mono)[column], (*mono)[6 + column]);
    }
    effect.SetU8(ANDROID_CONTROL_EFFECT_MODE, ANDROID_CONTROL_EFFECT_MODE_NEGATIVE);
    const auto negative = ParseSettings(effect, *isp).look.curves;
    ASSERT_EQ(negative[1].size(), isp->post_processing()->tone_curve.size());
    EXPECT_FLOAT_EQ(negative[1][1], 1.0f);
    EXPECT_NEAR(negative[1].back(), 0.0f, 1e-3f);

    Metadata settings = *preview;
    settings.SetU8(ANDROID_EDGE_MODE, ANDROID_EDGE_MODE_OFF);
    settings.SetU8(ANDROID_NOISE_REDUCTION_MODE, ANDROID_NOISE_REDUCTION_MODE_OFF);
    settings.SetU8(ANDROID_SHADING_MODE, ANDROID_SHADING_MODE_OFF);
    settings.SetU8(ANDROID_COLOR_CORRECTION_MODE, ANDROID_COLOR_CORRECTION_MODE_TRANSFORM_MATRIX);
    settings.Set(ANDROID_COLOR_CORRECTION_GAINS, std::vector<float>{3.0f, 2.0f, 2.0f, 4.0f});
    settings.Set(ANDROID_COLOR_CORRECTION_TRANSFORM,
                 std::vector<camera_metadata_rational_t>{
                         {1, 2}, {0, 1}, {0, 1}, {0, 1}, {9, 1}, {0, 1}, {0, 1}, {0, 1}, {1, 1}});
    RequestSettings parsed = ParseSettings(settings, *isp);
    EXPECT_FALSE(parsed.look.sharpen);
    EXPECT_FALSE(parsed.look.denoise);
    EXPECT_FALSE(parsed.look.shading);
    // Automatic white balance comes first.
    EXPECT_FALSE(parsed.look.ccm.has_value());
    EXPECT_FALSE(parsed.white_balance.has_value());
    settings.SetU8(ANDROID_CONTROL_AWB_MODE, ANDROID_CONTROL_AWB_MODE_OFF);
    parsed = ParseSettings(settings, *isp);
    EXPECT_EQ(parsed.look.ccm, (std::array<float, 9>{0.5f, 0, 0, 0, 4, 0, 0, 0, 1}));
    EXPECT_EQ(parsed.white_balance, (std::array<double, 2>{1.5, 2.0}));
    EXPECT_EQ(BuildResult(settings, parsed, 1, 1).GetU8(ANDROID_CONTROL_AWB_STATE),
              ANDROID_CONTROL_AWB_STATE_INACTIVE);

    settings.SetU8(ANDROID_TONEMAP_MODE, ANDROID_TONEMAP_MODE_CONTRAST_CURVE);
    const std::vector<float> curve = {0.0f, 0.0f, 0.5f, 0.75f, 1.0f, 1.0f};
    for (const uint32_t tag :
         {ANDROID_TONEMAP_CURVE_RED, ANDROID_TONEMAP_CURVE_GREEN, ANDROID_TONEMAP_CURVE_BLUE}) {
        settings.Set(tag, curve);
    }
    EXPECT_EQ(ParseSettings(settings, *isp).look.curves[2], curve);
    // Not in order: the usual curve.
    settings.Set(ANDROID_TONEMAP_CURVE_RED, std::vector<float>{1.0f, 0.0f, 0.0f, 1.0f});
    EXPECT_TRUE(ParseSettings(settings, *isp).look.curves[2].empty());
    settings.SetU8(ANDROID_TONEMAP_MODE, ANDROID_TONEMAP_MODE_GAMMA_VALUE);
    settings.SetFloat(ANDROID_TONEMAP_GAMMA, 2.0f);
    EXPECT_NEAR(ToneCurve(0.25, 0.0, ParseSettings(settings, *isp).look.curves[0]), 0.5, 0.01);

    settings = *preview;
    settings.SetU8(ANDROID_CONTROL_MODE, ANDROID_CONTROL_MODE_OFF);
    parsed = ParseSettings(settings, *isp);
    EXPECT_EQ(parsed.ae_mode, ANDROID_CONTROL_AE_MODE_OFF);
    EXPECT_EQ(parsed.awb_mode, ANDROID_CONTROL_AWB_MODE_OFF);
    EXPECT_EQ(parsed.af_mode, ANDROID_CONTROL_AF_MODE_OFF);
}

TEST(ParseSettingsTest, ManualExposureAndBoost) {
    CameraCandidate candidate;
    candidate.key = "/sys/devices/isp";
    FormatDescription format;
    format.fourcc = V4L2_PIX_FMT_SGRBG10P;
    format.sizes = {{2880, 2154, {{1, 30}}}};
    candidate.formats = {format};
    candidate.internal = true;
    candidate.sensor_exposure = CameraCandidate::SensorExposureInfo{
            .exposure = {4, 3000, 1, 100},
            .gain = {32, 512, 1, 32},
            .line_ns = 15'000,
    };
    auto isp = CameraDescription::Create(candidate);
    ASSERT_NE(isp, nullptr);
    Metadata settings;
    settings.SetU8(ANDROID_CONTROL_AE_MODE, ANDROID_CONTROL_AE_MODE_OFF);
    settings.SetI64(ANDROID_SENSOR_EXPOSURE_TIME, 100'000'000);
    settings.SetI32(ANDROID_SENSOR_SENSITIVITY, 5000);
    settings.SetI32(ANDROID_CONTROL_POST_RAW_SENSITIVITY_BOOST, 1200);
    const RequestSettings parsed = ParseSettings(settings, *isp);
    EXPECT_EQ(parsed.ae_mode, ANDROID_CONTROL_AE_MODE_OFF);
    EXPECT_EQ(parsed.exposure_time_ns, (*isp->exposure_time_range())[1]);
    EXPECT_EQ(parsed.sensitivity, 1600);
    EXPECT_EQ(parsed.post_raw_sensitivity_boost, 800);
    EXPECT_FALSE(parsed.frame_duration_ns.has_value());
    settings.SetI64(ANDROID_SENSOR_FRAME_DURATION, 50'000'000);
    EXPECT_EQ(ParseSettings(settings, *isp).frame_duration_ns, 50'000'000);
    settings.SetI64(ANDROID_SENSOR_FRAME_DURATION, 100'000'000'000);
    EXPECT_EQ(ParseSettings(settings, *isp).frame_duration_ns,
              isp->characteristics().GetI64(ANDROID_SENSOR_INFO_MAX_FRAME_DURATION));
    settings.SetU8(ANDROID_CONTROL_AE_MODE, ANDROID_CONTROL_AE_MODE_ON);
    EXPECT_FALSE(ParseSettings(settings, *isp).frame_duration_ns.has_value());
    EXPECT_EQ(BuildResult(settings, parsed, 1, 1).GetU8(ANDROID_CONTROL_AE_STATE),
              ANDROID_CONTROL_AE_STATE_INACTIVE);
}

TEST(ParseSettingsTest, SceneModes) {
    const std::string path = "/tmp/request_settings_scene_test.tuning";
    {
        std::ofstream out(path);
        ASSERT_TRUE(out.is_open());
        out << "black_level 64\nccm 1.5 -0.5 0 0 1 0 0 -0.5 1.5\n"
            << "awb_locus 0.4703 0.572 1.2057 0.2243\n"
            << "lsc_grid 2 2\nlsc_r 1 2 1 2\nlsc_gr 1 2 1 2\nlsc_gb 1 2 1 2\nlsc_b 1 2 1 2\n";
    }
    CameraCandidate candidate;
    candidate.key = "/sys/devices/isp";
    FormatDescription format;
    format.fourcc = V4L2_PIX_FMT_SGRBG10P;
    format.sizes = {{2880, 2154, {{1, 30}}}};
    candidate.formats = {format};
    candidate.internal = true;
    candidate.face_detection = true;
    candidate.properties.tuning = path;
    auto pipeline = std::make_shared<MediaPipeline>();
    pipeline->lens_subdev = "/dev/v4l-subdev1";
    candidate.pipeline = pipeline;
    candidate.sensor_exposure = CameraCandidate::SensorExposureInfo{
            .exposure = {4, 3000, 1, 100},
            .gain = {32, 512, 1, 32},
            .line_ns = 15'000,
    };
    auto isp = CameraDescription::Create(candidate);
    std::remove(path.c_str());
    ASSERT_NE(isp, nullptr);

    const auto make = [](uint8_t control, uint8_t scene) {
        Metadata s;
        s.SetU8(ANDROID_CONTROL_MODE, control);
        s.SetU8(ANDROID_CONTROL_SCENE_MODE, scene);
        s.SetU8(ANDROID_CONTROL_AE_MODE, ANDROID_CONTROL_AE_MODE_OFF);
        s.SetU8(ANDROID_CONTROL_AWB_MODE, ANDROID_CONTROL_AWB_MODE_OFF);
        s.SetU8(ANDROID_CONTROL_AF_MODE, ANDROID_CONTROL_AF_MODE_MACRO);
        s.SetI64(ANDROID_SENSOR_FRAME_DURATION, 50'000'000);
        s.Set(ANDROID_CONTROL_AE_TARGET_FPS_RANGE, std::vector<int32_t>{30, 30});
        return s;
    };

    // AUTO and OFF ignore scene modes completely.
    const RequestSettings auto_ignored =
            ParseSettings(make(ANDROID_CONTROL_MODE_AUTO, ANDROID_CONTROL_SCENE_MODE_NIGHT), *isp);
    EXPECT_EQ(auto_ignored.scene_mode, ANDROID_CONTROL_SCENE_MODE_DISABLED);
    EXPECT_EQ(auto_ignored.ae_mode, ANDROID_CONTROL_AE_MODE_OFF);
    EXPECT_DOUBLE_EQ(auto_ignored.scene_shadow_lift_scale, 1.0);
    EXPECT_FALSE(auto_ignored.scene_force_burst);
    const RequestSettings off_ignored =
            ParseSettings(make(ANDROID_CONTROL_MODE_OFF, ANDROID_CONTROL_SCENE_MODE_SUNSET), *isp);
    EXPECT_EQ(off_ignored.ae_mode, ANDROID_CONTROL_AE_MODE_OFF);
    EXPECT_EQ(off_ignored.awb_mode, ANDROID_CONTROL_AWB_MODE_OFF);
    EXPECT_FLOAT_EQ(off_ignored.look.wb_scale[0], 1.0f);

    // FACE_PRIORITY does not override AE/AWB/AF modes.
    const RequestSettings face = ParseSettings(
            make(ANDROID_CONTROL_MODE_USE_SCENE_MODE, ANDROID_CONTROL_SCENE_MODE_FACE_PRIORITY),
            *isp);
    EXPECT_TRUE(face.face_priority);
    EXPECT_EQ(face.ae_mode, ANDROID_CONTROL_AE_MODE_OFF);
    EXPECT_EQ(face.af_mode, ANDROID_CONTROL_AF_MODE_MACRO);

    // ACTION caps exposure time and enables low-light gain headroom.
    const Metadata action_req =
            make(ANDROID_CONTROL_MODE_USE_SCENE_MODE, ANDROID_CONTROL_SCENE_MODE_ACTION);
    const RequestSettings action = ParseSettings(action_req, *isp);
    EXPECT_EQ(action.ae_mode, ANDROID_CONTROL_AE_MODE_ON);
    EXPECT_EQ(action.awb_mode, ANDROID_CONTROL_AWB_MODE_AUTO);
    EXPECT_EQ(action.af_mode, ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE);
    EXPECT_FALSE(action.frame_duration_ns.has_value());
    EXPECT_EQ(action.scene_max_exposure_ns, 8'000'000);
    EXPECT_TRUE(action.scene_low_light_boost);
    const Metadata action_res = BuildResult(action_req, action, 1, 1);
    EXPECT_EQ(action_res.GetU8(ANDROID_CONTROL_AE_MODE), ANDROID_CONTROL_AE_MODE_ON);
    EXPECT_EQ(action_res.GetU8(ANDROID_CONTROL_AWB_MODE), ANDROID_CONTROL_AWB_MODE_AUTO);
    EXPECT_EQ(action_res.GetU8(ANDROID_CONTROL_AF_MODE), ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE);

    // PORTRAIT enables face priority with gentler contrast and saturation.
    const RequestSettings portrait = ParseSettings(
            make(ANDROID_CONTROL_MODE_USE_SCENE_MODE, ANDROID_CONTROL_SCENE_MODE_PORTRAIT), *isp);
    EXPECT_TRUE(portrait.face_priority);
    EXPECT_LT(portrait.look.contrast_delta, 0.0f);
    EXPECT_LT(portrait.look.saturation_scale, 1.0f);

    // LANDSCAPE forces infinity focus and crisp saturation/contrast.
    const Metadata land_req =
            make(ANDROID_CONTROL_MODE_USE_SCENE_MODE, ANDROID_CONTROL_SCENE_MODE_LANDSCAPE);
    const RequestSettings land = ParseSettings(land_req, *isp);
    EXPECT_EQ(land.af_mode, ANDROID_CONTROL_AF_MODE_OFF);
    EXPECT_FLOAT_EQ(land.focus_distance, 0.0f);
    EXPECT_GT(land.look.saturation_scale, 1.0f);
    EXPECT_GT(land.look.contrast_delta, 0.0f);
    EXPECT_FLOAT_EQ(BuildResult(land_req, land, 1, 1).GetFloat(ANDROID_LENS_FOCUS_DISTANCE)
                            .value_or(-1.0f),
                    0.0f);

    // NIGHT allows 15 fps long exposure, lifts shadows, and forces multi-frame still merge.
    const RequestSettings night = ParseSettings(
            make(ANDROID_CONTROL_MODE_USE_SCENE_MODE, ANDROID_CONTROL_SCENE_MODE_NIGHT), *isp);
    EXPECT_EQ(night.min_frame_rate, 15);
    EXPECT_TRUE(night.scene_low_light_boost);
    EXPECT_GT(night.scene_shadow_lift_scale, 1.0);
    EXPECT_TRUE(night.scene_force_burst);

    // HDR protects highlights (-EV), lifts shadows, and merges stills.
    const RequestSettings hdr = ParseSettings(
            make(ANDROID_CONTROL_MODE_USE_SCENE_MODE, ANDROID_CONTROL_SCENE_MODE_HDR), *isp);
    EXPECT_LT(hdr.scene_ev_bias, 0.0);
    EXPECT_GT(hdr.scene_shadow_lift_scale, 1.5);
    EXPECT_TRUE(hdr.scene_force_burst);

    // SUNSET and CANDLELIGHT apply warm white-balance biases.
    const RequestSettings sunset = ParseSettings(
            make(ANDROID_CONTROL_MODE_USE_SCENE_MODE, ANDROID_CONTROL_SCENE_MODE_SUNSET), *isp);
    EXPECT_GT(sunset.look.wb_scale[0], 1.0f);
    EXPECT_LT(sunset.look.wb_scale[1], 1.0f);
    EXPECT_GT(sunset.look.saturation_scale, 1.0f);
    const RequestSettings candle = ParseSettings(
            make(ANDROID_CONTROL_MODE_USE_SCENE_MODE, ANDROID_CONTROL_SCENE_MODE_CANDLELIGHT),
            *isp);
    EXPECT_GT(candle.look.wb_scale[0], sunset.look.wb_scale[0]);
    EXPECT_LT(candle.look.wb_scale[1], sunset.look.wb_scale[1]);
    EXPECT_GT(candle.scene_shadow_lift_scale, 1.0);
}

TEST(ToCaptureCoordinatesTest, FieldOfView) {
    const FieldOfView field = {0.0, 0.125, 1.0, 0.75};
    // More than the frame shows.
    EXPECT_EQ(ToCaptureCoordinates({0, 0, 4000, 3000}, {4000, 3000}, {1600, 900}, field),
              (Rect{0, 0, 1600, 900}));
    // The center half of the sensor.
    EXPECT_EQ(ToCaptureCoordinates({1000, 750, 2000, 1500}, {4000, 3000}, {1600, 900}, field),
              (Rect{400, 150, 800, 600}));
    // Above the frame.
    const Rect outside = ToCaptureCoordinates({0, 0, 100, 100}, {4000, 3000}, {1600, 900}, field);
    EXPECT_EQ(outside.y, 0);
    EXPECT_EQ(outside.height, 2);
}

TEST(ToCaptureCoordinatesTest, Scales) {
    EXPECT_EQ(ToCaptureCoordinates({0, 0, 1920, 1080}, {1920, 1080}, {640, 480}),
              (Rect{0, 0, 640, 480}));
    EXPECT_EQ(ToCaptureCoordinates({480, 270, 960, 540}, {1920, 1080}, {1280, 720}),
              (Rect{320, 180, 640, 360}));
    // Degenerate input stays inside the frame.
    const Rect clamped = ToCaptureCoordinates({1919, 1079, 1, 1}, {1920, 1080}, {640, 480});
    EXPECT_GE(clamped.width, 2);
    EXPECT_LE(clamped.x + clamped.width, 640);
    EXPECT_LE(clamped.y + clamped.height, 480);
}

TEST(ChooseFrameIntervalTest, Picks) {
    const std::vector<Fraction> intervals = {{1, 60}, {1, 30}, {1, 15}};
    auto rate = [&](int32_t max) { return ChooseFrameInterval(intervals, max).denominator; };
    EXPECT_EQ(rate(60), 60u);
    EXPECT_EQ(rate(30), 30u);
    EXPECT_EQ(rate(29), 15u);
    EXPECT_EQ(rate(5), 15u);
    EXPECT_EQ(ChooseFrameInterval({{1001, 30000}}, 30).denominator, 30000u);
    EXPECT_EQ(ChooseFrameInterval({}, 30).denominator, 30u);
}

TEST(BuildResultTest, DynamicKeys) {
    auto description = Webcam();
    ASSERT_NE(description, nullptr);
    Metadata settings;
    settings.SetU8(ANDROID_CONTROL_AE_LOCK, ANDROID_CONTROL_AE_LOCK_ON);
    settings.SetU8(ANDROID_CONTROL_CAPTURE_INTENT, ANDROID_CONTROL_CAPTURE_INTENT_PREVIEW);
    const RequestSettings parsed = ParseSettings(settings, *description);

    const Metadata result = BuildResult(settings, parsed, 12345, 2);
    EXPECT_EQ(result.GetI64(ANDROID_SENSOR_TIMESTAMP), 12345);
    EXPECT_EQ(result.GetU8(ANDROID_REQUEST_PIPELINE_DEPTH), 2);
    EXPECT_EQ(result.GetU8(ANDROID_CONTROL_AE_STATE), ANDROID_CONTROL_AE_STATE_LOCKED);
    EXPECT_EQ(result.GetU8(ANDROID_CONTROL_AWB_STATE), ANDROID_CONTROL_AWB_STATE_CONVERGED);
    EXPECT_EQ(result.GetU8(ANDROID_CONTROL_AF_STATE), ANDROID_CONTROL_AF_STATE_INACTIVE);
    // Settings are echoed.
    EXPECT_EQ(result.GetU8(ANDROID_CONTROL_CAPTURE_INTENT), ANDROID_CONTROL_CAPTURE_INTENT_PREVIEW);
    EXPECT_EQ(result.GetI32s(ANDROID_SCALER_CROP_REGION), (std::vector<int32_t>{0, 0, 1920, 1080}));
    EXPECT_EQ(result.GetI32s(ANDROID_CONTROL_AE_TARGET_FPS_RANGE), (std::vector<int32_t>{15, 30}));
}

}  // namespace
}  // namespace aidl::android::hardware::camera::mainline
