/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#include <linux/videodev2.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <set>
#include <tuple>

#include <aidl/android/hardware/camera/metadata/RequestAvailableDynamicRangeProfilesMap.h>
#include <aidl/android/hardware/graphics/common/Dataspace.h>
#include <aidl/android/hardware/graphics/common/PixelFormat.h>
#include <gtest/gtest.h>
#include <system/camera_metadata.h>

#include "device/CameraDescription.h"
#include "device/RequestTemplates.h"
#include "session/RequestSettings.h"
#include "tests/FakeVideoDevice.h"

namespace aidl::android::hardware::camera::mainline {
namespace {

using ::aidl::android::hardware::graphics::common::Dataspace;
using ::aidl::android::hardware::graphics::common::PixelFormat;
using device::Stream;
using device::StreamConfiguration;
using device::StreamConfigurationMode;
using device::StreamRotation;
using device::StreamType;
using metadata::RequestAvailableDynamicRangeProfilesMap;

CameraCandidate Webcam(bool internal = false, Facing facing = Facing::kBack, int rotation = 0) {
    CameraCandidate candidate;
    candidate.key = "/sys/devices/test";
    candidate.info = FakeVideoDevice::UvcInfo("video0", candidate.key);
    FormatDescription yuyv;
    yuyv.fourcc = V4L2_PIX_FMT_YUYV;
    yuyv.sizes = {{1920, 1080, {{1, 5}}}, {640, 480, {{1, 30}}}};
    FormatDescription mjpeg;
    mjpeg.fourcc = V4L2_PIX_FMT_MJPEG;
    mjpeg.sizes = {{1920, 1080, {{1, 30}}}, {1280, 720, {{1, 30}}}};
    candidate.formats = {yuyv, mjpeg};
    candidate.internal = internal;
    candidate.facing = facing;
    candidate.rotation = rotation;
    return candidate;
}

CameraCandidate IspCamera(bool with_lens = false) {
    CameraCandidate candidate;
    candidate.key = "/sys/devices/isp";
    candidate.info = FakeVideoDevice::UvcInfo("video0", candidate.key);
    FormatDescription raw;
    raw.fourcc = V4L2_PIX_FMT_SGRBG10P;
    raw.sizes = {{2880, 2154, {{1, 30}}}};
    candidate.formats = {raw};
    candidate.internal = true;
    candidate.facing = Facing::kBack;
    candidate.rotation = 90;
    if (with_lens) {
        auto pipeline = std::make_shared<MediaPipeline>();
        pipeline->lens_subdev = "/dev/v4l-subdev1";
        candidate.pipeline = pipeline;
    }
    return candidate;
}

Stream MakeStream(int id, int width, int height, PixelFormat format,
                  Dataspace dataspace = Dataspace::UNKNOWN) {
    Stream stream;
    stream.id = id;
    stream.streamType = StreamType::OUTPUT;
    stream.width = width;
    stream.height = height;
    stream.format = format;
    stream.dataSpace = dataspace;
    stream.rotation = StreamRotation::ROTATION_0;
    stream.groupId = -1;
    stream.dynamicRangeProfile = RequestAvailableDynamicRangeProfilesMap::
            ANDROID_REQUEST_AVAILABLE_DYNAMIC_RANGE_PROFILES_MAP_STANDARD;
    stream.colorSpace = -1;
    return stream;
}

StreamConfiguration Config(std::vector<Stream> streams) {
    StreamConfiguration config;
    config.streams = std::move(streams);
    config.operationMode = StreamConfigurationMode::NORMAL_MODE;
    return config;
}

TEST(CameraDescriptionTest, ExternalCharacteristics) {
    auto description = CameraDescription::Create(Webcam());
    ASSERT_NE(description, nullptr);
    const Metadata& m = description->characteristics();
    EXPECT_EQ(m.GetU8(ANDROID_INFO_SUPPORTED_HARDWARE_LEVEL),
              ANDROID_INFO_SUPPORTED_HARDWARE_LEVEL_EXTERNAL);
    EXPECT_EQ(m.GetU8(ANDROID_LENS_FACING), ANDROID_LENS_FACING_EXTERNAL);
    EXPECT_EQ(m.GetI32(ANDROID_SENSOR_ORIENTATION), 0);
    EXPECT_EQ(m.GetI32s(ANDROID_SENSOR_INFO_ACTIVE_ARRAY_SIZE),
              (std::vector<int32_t>{0, 0, 1920, 1080}));
}

TEST(CameraDescriptionTest, InternalCharacteristics) {
    auto description = CameraDescription::Create(Webcam(true, Facing::kFront, 270));
    ASSERT_NE(description, nullptr);
    const Metadata& m = description->characteristics();
    EXPECT_EQ(m.GetU8(ANDROID_INFO_SUPPORTED_HARDWARE_LEVEL),
              ANDROID_INFO_SUPPORTED_HARDWARE_LEVEL_LIMITED);
    EXPECT_EQ(m.GetU8(ANDROID_LENS_FACING), ANDROID_LENS_FACING_FRONT);
    EXPECT_EQ(m.GetI32(ANDROID_SENSOR_ORIENTATION), 270);

    auto back = CameraDescription::Create(Webcam(true, Facing::kBack, 90));
    ASSERT_NE(back, nullptr);
    EXPECT_EQ(back->characteristics().GetU8(ANDROID_LENS_FACING), ANDROID_LENS_FACING_BACK);
}

TEST(CameraDescriptionTest, TuningLensOptics) {
    const std::string path = "/tmp/camera_description_lens_test.tuning";
    {
        std::ofstream out(path);
        ASSERT_TRUE(out.is_open());
        out << "lens 5.54 2.4 36.4\n";
    }
    CameraCandidate candidate = Webcam(true, Facing::kBack, 90);
    candidate.properties.tuning = path;
    auto description = CameraDescription::Create(candidate);
    std::remove(path.c_str());
    ASSERT_NE(description, nullptr);
    const float expected_width = 2.0f * 5.54f * std::tan(36.4f / 2.0f * M_PI / 180.0f);
    const float expected_height = expected_width * 1080.0f / 1920.0f;
    EXPECT_FLOAT_EQ(description->focal_length(), 5.54f);
    EXPECT_FLOAT_EQ(description->aperture(), 2.4f);
    const Metadata& m = description->characteristics();
    auto focal = m.Find(ANDROID_LENS_INFO_AVAILABLE_FOCAL_LENGTHS);
    auto aperture = m.Find(ANDROID_LENS_INFO_AVAILABLE_APERTURES);
    auto size = m.Find(ANDROID_SENSOR_INFO_PHYSICAL_SIZE);
    ASSERT_TRUE(focal.has_value());
    ASSERT_TRUE(aperture.has_value());
    ASSERT_TRUE(size.has_value());
    EXPECT_FLOAT_EQ(focal->data.f[0], 5.54f);
    EXPECT_FLOAT_EQ(aperture->data.f[0], 2.4f);
    EXPECT_FLOAT_EQ(size->data.f[0], expected_width);
    EXPECT_FLOAT_EQ(size->data.f[1], expected_height);
}

std::vector<uint8_t> U8s(const Metadata& m, uint32_t tag) {
    const auto entry = m.Find(tag);
    if (!entry.has_value()) return {};
    return std::vector<uint8_t>(entry->data.u8, entry->data.u8 + entry->count);
}

TEST(CameraDescriptionTest, FaceDetection) {
    CameraCandidate candidate = Webcam();
    auto description = CameraDescription::Create(candidate);
    ASSERT_NE(description, nullptr);
    const Metadata& without = description->characteristics();
    EXPECT_EQ(U8s(without, ANDROID_STATISTICS_INFO_AVAILABLE_FACE_DETECT_MODES),
              (std::vector<uint8_t>{ANDROID_STATISTICS_FACE_DETECT_MODE_OFF}));
    EXPECT_EQ(without.GetI32(ANDROID_STATISTICS_INFO_MAX_FACE_COUNT), 0);
    EXPECT_EQ(U8s(without, ANDROID_CONTROL_AVAILABLE_SCENE_MODES),
              (std::vector<uint8_t>{ANDROID_CONTROL_SCENE_MODE_DISABLED}));

    candidate.face_detection = true;
    description = CameraDescription::Create(candidate);
    ASSERT_NE(description, nullptr);
    const Metadata& with = description->characteristics();
    EXPECT_EQ(U8s(with, ANDROID_STATISTICS_INFO_AVAILABLE_FACE_DETECT_MODES),
              (std::vector<uint8_t>{ANDROID_STATISTICS_FACE_DETECT_MODE_OFF,
                                    ANDROID_STATISTICS_FACE_DETECT_MODE_SIMPLE}));
    EXPECT_GE(with.GetI32(ANDROID_STATISTICS_INFO_MAX_FACE_COUNT).value_or(0), 4);
    // The framework wants the scene mode with it, and the control mode with that.
    EXPECT_EQ(U8s(with, ANDROID_CONTROL_AVAILABLE_SCENE_MODES),
              (std::vector<uint8_t>{ANDROID_CONTROL_SCENE_MODE_FACE_PRIORITY}));
    const auto modes = U8s(with, ANDROID_CONTROL_AVAILABLE_MODES);
    EXPECT_NE(std::find(modes.begin(), modes.end(), ANDROID_CONTROL_MODE_USE_SCENE_MODE),
              modes.end());
    const auto keys = with.GetI32s(ANDROID_REQUEST_AVAILABLE_RESULT_KEYS);
    EXPECT_NE(std::find(keys.begin(), keys.end(), ANDROID_STATISTICS_FACE_RECTANGLES), keys.end());
}

TEST(CameraDescriptionTest, VideoStabilization) {
    const std::string path = "/tmp/camera_description_stabilization_test.tuning";
    const auto create = [&](const std::string& tuning, bool gyroscope, bool hardware_isp) {
        std::ofstream(path) << tuning;
        CameraCandidate candidate = IspCamera();
        candidate.properties.tuning = path;
        candidate.gyroscope = gyroscope;
        auto pipeline = std::make_shared<MediaPipeline>();
        if (hardware_isp) pipeline->isp_paths.emplace_back();
        candidate.pipeline = pipeline;
        auto description = CameraDescription::Create(candidate);
        remove(path.c_str());
        return description;
    };
    const auto modes = [](const CameraDescription& description) {
        const auto entry = description.characteristics().Find(
                ANDROID_CONTROL_AVAILABLE_VIDEO_STABILIZATION_MODES);
        return entry.has_value()
                       ? std::vector<uint8_t>(entry->data.u8, entry->data.u8 + entry->count)
                       : std::vector<uint8_t>{};
    };
    const std::string tuning = "lens 4.0 1.7 65\ngyro_offset -1.5\n";
    const std::vector<uint8_t> off = {ANDROID_CONTROL_VIDEO_STABILIZATION_MODE_OFF};
    for (const auto& description :
         {create(tuning, false, true), create(tuning, true, false),
          create("lens 4.0 1.7 65\n", true, true), create("gyro_offset 0\n", true, true)}) {
        ASSERT_NE(description, nullptr);
        EXPECT_FALSE(description->stabilization().has_value());
        EXPECT_EQ(modes(*description), off);
        EXPECT_FALSE(description->characteristics()
                             .Find(ANDROID_REQUEST_AVAILABLE_SESSION_KEYS)
                             .has_value());
    }

    const auto description = create(tuning, true, true);
    ASSERT_NE(description, nullptr);
    ASSERT_TRUE(description->stabilization().has_value());
    EXPECT_NEAR(description->stabilization()->focal_length,
                0.5 / std::tan(32.5 * M_PI / 180), 1e-4);
    EXPECT_EQ(description->stabilization()->gyro_offset_ns, -1'500'000);
    EXPECT_EQ(modes(*description),
              (std::vector<uint8_t>{ANDROID_CONTROL_VIDEO_STABILIZATION_MODE_OFF,
                                    ANDROID_CONTROL_VIDEO_STABILIZATION_MODE_ON}));
    EXPECT_EQ(description->characteristics().GetI32s(ANDROID_REQUEST_AVAILABLE_SESSION_KEYS),
              std::vector<int32_t>{ANDROID_CONTROL_VIDEO_STABILIZATION_MODE});

    // In requests, but not those of high speed sessions.
    Metadata settings;
    EXPECT_FALSE(ParseSettings(settings, *description).stabilize);
    settings.SetU8(ANDROID_CONTROL_VIDEO_STABILIZATION_MODE,
                   ANDROID_CONTROL_VIDEO_STABILIZATION_MODE_ON);
    const RequestSettings parsed = ParseSettings(settings, *description);
    EXPECT_TRUE(parsed.stabilize);
    EXPECT_EQ(BuildResult(settings, parsed, 0, 1).GetU8(ANDROID_CONTROL_VIDEO_STABILIZATION_MODE),
              ANDROID_CONTROL_VIDEO_STABILIZATION_MODE_ON);
    const RequestSettings fast = ParseSettings(settings, *description, {{{1280, 720}, 120}});
    EXPECT_FALSE(fast.stabilize);
    EXPECT_EQ(BuildResult(settings, fast, 0, 1).GetU8(ANDROID_CONTROL_VIDEO_STABILIZATION_MODE),
              ANDROID_CONTROL_VIDEO_STABILIZATION_MODE_OFF);
}

TEST(CameraDescriptionTest, Flash) {
    auto none = CameraDescription::Create(Webcam(true, Facing::kBack, 90));
    ASSERT_NE(none, nullptr);
    EXPECT_FALSE(none->has_flash());
    EXPECT_EQ(none->characteristics().GetU8(ANDROID_FLASH_INFO_AVAILABLE),
              ANDROID_FLASH_INFO_AVAILABLE_FALSE);
    EXPECT_EQ(U8s(none->characteristics(), ANDROID_CONTROL_AE_AVAILABLE_MODES),
              std::vector<uint8_t>{ANDROID_CONTROL_AE_MODE_ON});

    auto flash = CameraDescription::Create(Webcam(true, Facing::kBack, 90), 40);
    ASSERT_NE(flash, nullptr);
    const Metadata& m = flash->characteristics();
    EXPECT_EQ(m.GetU8(ANDROID_FLASH_INFO_AVAILABLE), ANDROID_FLASH_INFO_AVAILABLE_TRUE);
    EXPECT_EQ(m.GetI32(ANDROID_FLASH_INFO_STRENGTH_MAXIMUM_LEVEL), 40);
    EXPECT_EQ(m.GetI32(ANDROID_FLASH_INFO_STRENGTH_DEFAULT_LEVEL), 40);
    EXPECT_EQ(
            U8s(m, ANDROID_CONTROL_AE_AVAILABLE_MODES),
            (std::vector<uint8_t>{ANDROID_CONTROL_AE_MODE_ON, ANDROID_CONTROL_AE_MODE_ON_AUTO_FLASH,
                                  ANDROID_CONTROL_AE_MODE_ON_ALWAYS_FLASH,
                                  ANDROID_CONTROL_AE_MODE_ON_AUTO_FLASH_REDEYE}));

    // A single level: no strength control.
    auto single = CameraDescription::Create(Webcam(true, Facing::kBack, 90), 1);
    ASSERT_NE(single, nullptr);
    EXPECT_FALSE(single->characteristics()
                         .GetI32(ANDROID_FLASH_INFO_STRENGTH_MAXIMUM_LEVEL)
                         .has_value());
}

TEST(CameraDescriptionTest, CharacteristicsKeysListEveryKey) {
    auto description = CameraDescription::Create(Webcam());
    ASSERT_NE(description, nullptr);
    const Metadata& m = description->characteristics();
    const auto listed = m.GetI32s(ANDROID_REQUEST_AVAILABLE_CHARACTERISTICS_KEYS);
    const std::set<int32_t> keys(listed.begin(), listed.end());
    for (const int32_t tag : m.Tags()) {
        EXPECT_EQ(keys.count(tag), 1u) << get_camera_metadata_tag_name(tag);
    }
    EXPECT_EQ(keys.size(), m.EntryCount());
}

TEST(CameraDescriptionTest, StreamConfigurationsHaveDurations) {
    auto description = CameraDescription::Create(Webcam());
    ASSERT_NE(description, nullptr);
    const Metadata& m = description->characteristics();

    const auto configs = m.GetI32s(ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS);
    ASSERT_EQ(configs.size() % 4, 0u);
    ASSERT_FALSE(configs.empty());
    auto durations = m.Find(ANDROID_SCALER_AVAILABLE_MIN_FRAME_DURATIONS);
    auto stalls = m.Find(ANDROID_SCALER_AVAILABLE_STALL_DURATIONS);
    ASSERT_TRUE(durations.has_value());
    ASSERT_TRUE(stalls.has_value());

    std::set<std::tuple<int64_t, int64_t, int64_t>> with_duration;
    for (size_t i = 0; i + 3 < durations->count; i += 4) {
        EXPECT_GT(durations->data.i64[i + 3], 0);
        with_duration.insert(
                {durations->data.i64[i], durations->data.i64[i + 1], durations->data.i64[i + 2]});
    }
    std::set<int32_t> formats;
    for (size_t i = 0; i < configs.size(); i += 4) {
        formats.insert(configs[i]);
        EXPECT_EQ(configs[i + 3], ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT);
        EXPECT_EQ(with_duration.count({configs[i], configs[i + 1], configs[i + 2]}), 1u);
    }
    EXPECT_EQ(formats, (std::set<int32_t>{static_cast<int32_t>(PixelFormat::BLOB),
                                          static_cast<int32_t>(PixelFormat::IMPLEMENTATION_DEFINED),
                                          static_cast<int32_t>(PixelFormat::YCBCR_420_888)}));
    EXPECT_EQ(stalls->count, durations->count);
}

TEST(CameraDescriptionTest, FpsRanges) {
    auto description = CameraDescription::Create(Webcam());
    ASSERT_NE(description, nullptr);
    const auto& ranges = description->fps_ranges();
    auto has = [&](int32_t min, int32_t max) {
        return std::find(ranges.begin(), ranges.end(), std::array<int32_t, 2>{min, max}) !=
               ranges.end();
    };
    EXPECT_TRUE(has(30, 30));
    EXPECT_TRUE(has(15, 30));
    EXPECT_TRUE(has(5, 5));
    EXPECT_FALSE(has(15, 5));
    EXPECT_EQ(description->characteristics().GetI64(ANDROID_SENSOR_INFO_MAX_FRAME_DURATION),
              200'000'000);
}

TEST(CameraDescriptionTest, NoUsableSize) {
    CameraCandidate candidate = Webcam();
    candidate.formats.clear();
    EXPECT_EQ(CameraDescription::Create(candidate), nullptr);
}

TEST(CameraDescriptionTest, IspExposureCompensation) {
    auto webcam = CameraDescription::Create(Webcam());
    ASSERT_NE(webcam, nullptr);
    EXPECT_FALSE(webcam->has_isp());
    EXPECT_EQ(webcam->ae_compensation_range(), (std::array<int32_t, 2>{0, 0}));
    EXPECT_EQ(webcam->characteristics().GetI32s(ANDROID_CONTROL_AE_COMPENSATION_RANGE),
              (std::vector<int32_t>{0, 0}));

    auto isp = CameraDescription::Create(IspCamera());
    ASSERT_NE(isp, nullptr);
    EXPECT_TRUE(isp->has_isp());
    EXPECT_EQ(isp->ae_compensation_range(), (std::array<int32_t, 2>{-6, 6}));
    EXPECT_EQ(isp->characteristics().GetI32s(ANDROID_CONTROL_AE_COMPENSATION_RANGE),
              (std::vector<int32_t>{-6, 6}));
}

TEST(CameraDescriptionTest, IspAeRegions) {
    auto webcam = CameraDescription::Create(Webcam());
    ASSERT_NE(webcam, nullptr);
    EXPECT_EQ(webcam->characteristics().GetI32s(ANDROID_CONTROL_MAX_REGIONS),
              (std::vector<int32_t>{0, 0, 0}));
    const auto webcam_req =
            webcam->characteristics().GetI32s(ANDROID_REQUEST_AVAILABLE_REQUEST_KEYS);
    EXPECT_EQ(std::find(webcam_req.begin(), webcam_req.end(), ANDROID_CONTROL_AE_REGIONS),
              webcam_req.end());

    auto isp = CameraDescription::Create(IspCamera(/*with_lens=*/true));
    ASSERT_NE(isp, nullptr);
    EXPECT_EQ(isp->characteristics().GetI32s(ANDROID_CONTROL_MAX_REGIONS),
              (std::vector<int32_t>{1, 0, 1}));
    const auto req = isp->characteristics().GetI32s(ANDROID_REQUEST_AVAILABLE_REQUEST_KEYS);
    const auto res = isp->characteristics().GetI32s(ANDROID_REQUEST_AVAILABLE_RESULT_KEYS);
    EXPECT_NE(std::find(req.begin(), req.end(), ANDROID_CONTROL_AE_REGIONS), req.end());
    EXPECT_NE(std::find(res.begin(), res.end(), ANDROID_CONTROL_AE_REGIONS), res.end());
}

TEST(CameraDescriptionTest, IspLowLightBoost) {
    auto isp = CameraDescription::Create(IspCamera());
    ASSERT_NE(isp, nullptr);
    const Metadata& m = isp->characteristics();
    const auto modes = U8s(m, ANDROID_CONTROL_AE_AVAILABLE_MODES);
    EXPECT_NE(std::find(modes.begin(), modes.end(),
                        ANDROID_CONTROL_AE_MODE_ON_LOW_LIGHT_BOOST_BRIGHTNESS_PRIORITY),
              modes.end());
    const auto range = m.Find(ANDROID_CONTROL_LOW_LIGHT_BOOST_INFO_LUMINANCE_RANGE);
    ASSERT_TRUE(range.has_value());
    ASSERT_EQ(range->count, 2u);
    EXPECT_FLOAT_EQ(range->data.f[0], 0.3f);
    EXPECT_FLOAT_EQ(range->data.f[1], 30.0f);
    const auto req = m.GetI32s(ANDROID_REQUEST_AVAILABLE_REQUEST_KEYS);
    const auto res = m.GetI32s(ANDROID_REQUEST_AVAILABLE_RESULT_KEYS);
    EXPECT_EQ(std::find(req.begin(), req.end(), ANDROID_CONTROL_LOW_LIGHT_BOOST_STATE), req.end());
    EXPECT_NE(std::find(res.begin(), res.end(), ANDROID_CONTROL_LOW_LIGHT_BOOST_STATE), res.end());
}

TEST(CameraDescriptionTest, IspAwbPresets) {
    auto no_locus = CameraDescription::Create(IspCamera());
    ASSERT_NE(no_locus, nullptr);
    EXPECT_EQ(U8s(no_locus->characteristics(), ANDROID_CONTROL_AWB_AVAILABLE_MODES),
              std::vector<uint8_t>{ANDROID_CONTROL_AWB_MODE_AUTO});

    const std::string path = "/tmp/camera_description_awb_test.tuning";
    {
        std::ofstream out(path);
        ASSERT_TRUE(out.is_open());
        out << "awb_locus 0.4703 0.572 0.6002 0.3619 1.2057 0.2243\n";
    }
    CameraCandidate candidate = IspCamera();
    candidate.properties.tuning = path;
    auto isp = CameraDescription::Create(candidate);
    std::remove(path.c_str());
    ASSERT_NE(isp, nullptr);
    EXPECT_EQ(U8s(isp->characteristics(), ANDROID_CONTROL_AWB_AVAILABLE_MODES),
              (std::vector<uint8_t>{ANDROID_CONTROL_AWB_MODE_AUTO,
                                    ANDROID_CONTROL_AWB_MODE_INCANDESCENT,
                                    ANDROID_CONTROL_AWB_MODE_FLUORESCENT,
                                    ANDROID_CONTROL_AWB_MODE_WARM_FLUORESCENT,
                                    ANDROID_CONTROL_AWB_MODE_DAYLIGHT,
                                    ANDROID_CONTROL_AWB_MODE_CLOUDY_DAYLIGHT,
                                    ANDROID_CONTROL_AWB_MODE_SHADE}));
}

TEST(CameraDescriptionTest, RawOutput) {
    auto plain = CameraDescription::Create(IspCamera());
    ASSERT_NE(plain, nullptr);
    EXPECT_FALSE(plain->raw_output().has_value());

    const std::string path = "/tmp/camera_description_raw_test.tuning";
    {
        std::ofstream out(path);
        ASSERT_TRUE(out.is_open());
        out << "black_level 64\nccm 1.5 -0.5 0 0 1 0 0 -0.5 1.5\n"
            << "awb_locus 0.4703 0.572 1.2057 0.2243\n"
            << "lsc_grid 2 2\nlsc_r 1 2 1 2\nlsc_gr 1 2 1 2\nlsc_gb 1 2 1 2\nlsc_b 1 2 1 2\n";
    }
    CameraCandidate candidate = IspCamera();
    candidate.properties.tuning = path;
    auto isp = CameraDescription::Create(candidate);
    std::remove(path.c_str());
    ASSERT_NE(isp, nullptr);
    ASSERT_TRUE(isp->raw_output().has_value());
    EXPECT_EQ(isp->raw_output()->size, (Size{2880, 2154}));
    const Metadata& m = isp->characteristics();
    EXPECT_EQ(U8s(m, ANDROID_REQUEST_AVAILABLE_CAPABILITIES),
              (std::vector<uint8_t>{ANDROID_REQUEST_AVAILABLE_CAPABILITIES_BACKWARD_COMPATIBLE,
                                    ANDROID_REQUEST_AVAILABLE_CAPABILITIES_RAW}));
    EXPECT_EQ(m.GetI32(ANDROID_SENSOR_INFO_WHITE_LEVEL), 1023);
    EXPECT_EQ(m.GetI32s(ANDROID_SENSOR_BLACK_LEVEL_PATTERN), std::vector<int32_t>(4, 64));
    EXPECT_EQ(m.GetU8(ANDROID_SENSOR_INFO_COLOR_FILTER_ARRANGEMENT),
              ANDROID_SENSOR_INFO_COLOR_FILTER_ARRANGEMENT_GRBG);
    EXPECT_EQ(m.GetI32s(ANDROID_LENS_INFO_SHADING_MAP_SIZE), (std::vector<int32_t>{2, 2}));
    EXPECT_EQ(m.GetI32s(ANDROID_REQUEST_MAX_NUM_OUTPUT_STREAMS),
              (std::vector<int32_t>{1, kMaxProcessedStreams, kMaxStallingStreams}));

    std::string why;
    EXPECT_TRUE(isp->PlanStreams(Config({MakeStream(0, 2880, 2154, PixelFormat::RAW16),
                                         MakeStream(1, 640, 480, PixelFormat::YCBCR_420_888)}),
                                 &why)
                        .has_value())
            << why;
    EXPECT_FALSE(isp->PlanStreams(Config({MakeStream(0, 640, 480, PixelFormat::RAW16)}), &why)
                         .has_value());
    EXPECT_FALSE(plain->PlanStreams(Config({MakeStream(0, 2880, 2154, PixelFormat::RAW16)}), &why)
                         .has_value());
}

TEST(CameraDescriptionTest, PostProcessing) {
    const std::string path = "/tmp/camera_description_post_test.tuning";
    {
        std::ofstream out(path);
        ASSERT_TRUE(out.is_open());
        out << "black_level 64\nccm 1.5 -0.5 0 0 1 0 0 -0.5 1.5\n"
            << "awb_locus 0.4703 0.572 1.2057 0.2243\n"
            << "lsc_grid 2 2\nlsc_r 1 2 1 2\nlsc_gr 1 2 1 2\nlsc_gb 1 2 1 2\nlsc_b 1 2 1 2\n";
    }
    CameraCandidate candidate = IspCamera();
    candidate.properties.tuning = path;
    candidate.sensor_exposure = CameraCandidate::SensorExposureInfo{
            .exposure = {4, 3000, 1, 100},
            .gain = {32, 512, 1, 32},
            .line_ns = 15'000,
    };
    auto isp = CameraDescription::Create(candidate);
    std::remove(path.c_str());
    ASSERT_NE(isp, nullptr);
    ASSERT_TRUE(isp->post_processing().has_value());
    const Metadata& m = isp->characteristics();
    const auto has = [&](uint32_t tag, uint8_t value) {
        const auto values = U8s(m, tag);
        return std::find(values.begin(), values.end(), value) != values.end();
    };
    EXPECT_TRUE(has(ANDROID_REQUEST_AVAILABLE_CAPABILITIES,
                    ANDROID_REQUEST_AVAILABLE_CAPABILITIES_MANUAL_POST_PROCESSING));
    EXPECT_TRUE(has(ANDROID_CONTROL_AVAILABLE_MODES, ANDROID_CONTROL_MODE_OFF));
    EXPECT_TRUE(has(ANDROID_CONTROL_AWB_AVAILABLE_MODES, ANDROID_CONTROL_AWB_MODE_OFF));
    EXPECT_TRUE(has(ANDROID_EDGE_AVAILABLE_EDGE_MODES, ANDROID_EDGE_MODE_FAST));
    EXPECT_EQ(U8s(m, ANDROID_HOT_PIXEL_AVAILABLE_HOT_PIXEL_MODES),
              (std::vector<uint8_t>{ANDROID_HOT_PIXEL_MODE_OFF, ANDROID_HOT_PIXEL_MODE_FAST,
                                    ANDROID_HOT_PIXEL_MODE_HIGH_QUALITY}));
    EXPECT_TRUE(has(ANDROID_TONEMAP_AVAILABLE_TONE_MAP_MODES,
                    ANDROID_TONEMAP_MODE_CONTRAST_CURVE));
    EXPECT_GE(m.GetI32(ANDROID_TONEMAP_MAX_CURVE_POINTS).value_or(0), 64);
    const auto keys = m.GetI32s(ANDROID_REQUEST_AVAILABLE_REQUEST_KEYS);
    EXPECT_EQ(std::count(keys.begin(), keys.end(), ANDROID_COLOR_CORRECTION_GAINS), 1);

    const auto still = BuildRequestTemplate(*isp, device::RequestTemplate::STILL_CAPTURE);
    ASSERT_TRUE(still.has_value());
    EXPECT_EQ(still->GetU8(ANDROID_NOISE_REDUCTION_MODE),
              ANDROID_NOISE_REDUCTION_MODE_HIGH_QUALITY);
    EXPECT_EQ(still->GetU8(ANDROID_HOT_PIXEL_MODE), ANDROID_HOT_PIXEL_MODE_HIGH_QUALITY);
    const auto preview = BuildRequestTemplate(*isp, device::RequestTemplate::PREVIEW);
    ASSERT_TRUE(preview.has_value());
    EXPECT_EQ(preview->GetU8(ANDROID_TONEMAP_MODE), ANDROID_TONEMAP_MODE_FAST);
    EXPECT_EQ(preview->GetU8(ANDROID_HOT_PIXEL_MODE), ANDROID_HOT_PIXEL_MODE_FAST);

    // Without shading correction there is no map to report.
    auto plain = CameraDescription::Create(IspCamera());
    ASSERT_NE(plain, nullptr);
    EXPECT_FALSE(plain->post_processing().has_value());
    EXPECT_EQ(U8s(plain->characteristics(), ANDROID_EDGE_AVAILABLE_EDGE_MODES),
              std::vector<uint8_t>{ANDROID_EDGE_MODE_OFF});
    EXPECT_EQ(U8s(plain->characteristics(), ANDROID_HOT_PIXEL_AVAILABLE_HOT_PIXEL_MODES),
              std::vector<uint8_t>{ANDROID_HOT_PIXEL_MODE_OFF});
}

TEST(CameraDescriptionTest, IspManualExposure) {
    CameraCandidate candidate = IspCamera();
    candidate.sensor_exposure = CameraCandidate::SensorExposureInfo{
            .exposure = {4, 3000, 1, 100},
            .gain = {32, 512, 1, 32},
            .line_ns = 15'000,
    };
    auto isp = CameraDescription::Create(candidate);
    ASSERT_NE(isp, nullptr);
    EXPECT_TRUE(isp->has_manual_exposure());
    const Metadata& m = isp->characteristics();
    const auto modes = U8s(m, ANDROID_CONTROL_AE_AVAILABLE_MODES);
    EXPECT_NE(std::find(modes.begin(), modes.end(), ANDROID_CONTROL_AE_MODE_OFF), modes.end());
    EXPECT_EQ(m.GetI32s(ANDROID_CONTROL_POST_RAW_SENSITIVITY_BOOST_RANGE),
              (std::vector<int32_t>{100, 800}));
    auto exp_range = m.Find(ANDROID_SENSOR_INFO_EXPOSURE_TIME_RANGE);
    ASSERT_TRUE(exp_range.has_value());
    ASSERT_EQ(exp_range->count, 2u);
    EXPECT_EQ(exp_range->data.i64[0], 60'000);
    EXPECT_LE(exp_range->data.i64[1],
              m.GetI64(ANDROID_SENSOR_INFO_MAX_FRAME_DURATION).value_or(0));
    EXPECT_EQ(exp_range->data.i64[1], 45'000'000);
    EXPECT_EQ(m.GetI32s(ANDROID_SENSOR_INFO_SENSITIVITY_RANGE), (std::vector<int32_t>{100, 1600}));
    EXPECT_EQ(m.GetI32(ANDROID_SENSOR_MAX_ANALOG_SENSITIVITY), 1600);
    const auto caps = U8s(m, ANDROID_REQUEST_AVAILABLE_CAPABILITIES);
    EXPECT_EQ(std::find(caps.begin(), caps.end(),
                        ANDROID_REQUEST_AVAILABLE_CAPABILITIES_MANUAL_SENSOR) -
                      caps.begin(),
              1);
    const auto keys = m.GetI32s(ANDROID_REQUEST_AVAILABLE_REQUEST_KEYS);
    EXPECT_EQ(std::count(keys.begin(), keys.end(), ANDROID_SENSOR_FRAME_DURATION), 1);
    EXPECT_EQ(m.GetI32(ANDROID_SYNC_MAX_LATENCY), ANDROID_SYNC_MAX_LATENCY_PER_FRAME_CONTROL);
    EXPECT_EQ(U8s(m, ANDROID_CONTROL_AVAILABLE_SCENE_MODES),
              (std::vector<uint8_t>{ANDROID_CONTROL_SCENE_MODE_ACTION,
                                    ANDROID_CONTROL_SCENE_MODE_PORTRAIT,
                                    ANDROID_CONTROL_SCENE_MODE_LANDSCAPE,
                                    ANDROID_CONTROL_SCENE_MODE_NIGHT,
                                    ANDROID_CONTROL_SCENE_MODE_HDR,
                                    ANDROID_CONTROL_SCENE_MODE_SUNSET,
                                    ANDROID_CONTROL_SCENE_MODE_CANDLELIGHT}));
    const auto modes_avail = U8s(m, ANDROID_CONTROL_AVAILABLE_MODES);
    EXPECT_NE(std::find(modes_avail.begin(), modes_avail.end(),
                        ANDROID_CONTROL_MODE_USE_SCENE_MODE),
              modes_avail.end());
    // Without sensor exposure controls, ACTION is omitted.
    auto no_exp = CameraDescription::Create(IspCamera());
    ASSERT_NE(no_exp, nullptr);
    EXPECT_EQ(no_exp->characteristics().GetI32(ANDROID_SYNC_MAX_LATENCY),
              ANDROID_SYNC_MAX_LATENCY_UNKNOWN);
    const auto no_exp_scenes = U8s(no_exp->characteristics(), ANDROID_CONTROL_AVAILABLE_SCENE_MODES);
    EXPECT_EQ(std::find(no_exp_scenes.begin(), no_exp_scenes.end(),
                        ANDROID_CONTROL_SCENE_MODE_ACTION),
              no_exp_scenes.end());
    EXPECT_NE(std::find(no_exp_scenes.begin(), no_exp_scenes.end(),
                        ANDROID_CONTROL_SCENE_MODE_SUNSET),
              no_exp_scenes.end());
}

TEST(PlanStreamsTest, Supported) {
    auto description = CameraDescription::Create(Webcam());
    ASSERT_NE(description, nullptr);
    std::string why;

    auto mode = description->PlanStreams(
            Config({MakeStream(0, 1280, 720, PixelFormat::IMPLEMENTATION_DEFINED),
                    MakeStream(1, 640, 480, PixelFormat::YCBCR_420_888),
                    MakeStream(2, 1920, 1080, PixelFormat::BLOB, Dataspace::JFIF)}),
            &why);
    ASSERT_TRUE(mode.has_value()) << why;
    EXPECT_EQ(mode->size, (Size{1920, 1080}));

    // A standard size that is no capture size.
    mode = description->PlanStreams(Config({MakeStream(0, 320, 240, PixelFormat::YCBCR_420_888)}),
                                    &why);
    ASSERT_TRUE(mode.has_value()) << why;
    EXPECT_EQ(mode->size, (Size{640, 480}));
}

TEST(PlanStreamsTest, Rejected) {
    auto description = CameraDescription::Create(Webcam());
    ASSERT_NE(description, nullptr);
    std::string why;

    auto reject = [&](StreamConfiguration config) {
        why.clear();
        EXPECT_FALSE(description->PlanStreams(config, &why).has_value());
        EXPECT_FALSE(why.empty());
    };

    reject(Config({}));
    reject(Config({MakeStream(0, 640, 480, PixelFormat::YCBCR_420_888),
                   MakeStream(1, 640, 480, PixelFormat::YCBCR_420_888),
                   MakeStream(2, 640, 480, PixelFormat::YCBCR_420_888),
                   MakeStream(3, 640, 480, PixelFormat::IMPLEMENTATION_DEFINED)}));
    reject(Config({MakeStream(0, 640, 480, PixelFormat::BLOB),
                   MakeStream(1, 640, 480, PixelFormat::BLOB)}));
    reject(Config({MakeStream(0, 700, 500, PixelFormat::YCBCR_420_888)}));
    reject(Config({MakeStream(0, 640, 480, PixelFormat::RGBA_8888)}));
    reject(Config({MakeStream(0, 640, 480, PixelFormat::BLOB, Dataspace::DEPTH)}));
    reject(Config({MakeStream(0, 640, 480, PixelFormat::BLOB, Dataspace::HEIF)}));

    auto rotated = MakeStream(0, 640, 480, PixelFormat::YCBCR_420_888);
    rotated.rotation = StreamRotation::ROTATION_90;
    reject(Config({rotated}));

    auto input = MakeStream(0, 640, 480, PixelFormat::YCBCR_420_888);
    input.streamType = StreamType::INPUT;
    reject(Config({input}));

    auto physical = MakeStream(0, 640, 480, PixelFormat::YCBCR_420_888);
    physical.physicalCameraId = "1";
    reject(Config({physical}));

    auto high_speed = Config({MakeStream(0, 640, 480, PixelFormat::YCBCR_420_888)});
    high_speed.operationMode = StreamConfigurationMode::CONSTRAINED_HIGH_SPEED_MODE;
    reject(high_speed);
}

CameraCandidate HighSpeedCamera(bool hardware_isp = true) {
    CameraCandidate candidate = IspCamera();
    candidate.formats[0].sizes = {{2880, 2154, {{1, 30}}},
                                  {1920, 1080, {{1, 120}}},
                                  {1280, 720, {{1, 240}}}};
    auto pipeline = std::make_shared<MediaPipeline>();
    if (hardware_isp) pipeline->isp_paths.emplace_back();
    candidate.pipeline = pipeline;
    return candidate;
}

TEST(CameraDescriptionTest, HighSpeed) {
    const auto offers = [](const CameraDescription& description) {
        const auto caps = U8s(description.characteristics(),
                              ANDROID_REQUEST_AVAILABLE_CAPABILITIES);
        return std::count(caps.begin(), caps.end(),
                          ANDROID_REQUEST_AVAILABLE_CAPABILITIES_CONSTRAINED_HIGH_SPEED_VIDEO) > 0;
    };
    auto description = CameraDescription::Create(HighSpeedCamera());
    ASSERT_NE(description, nullptr);
    EXPECT_TRUE(offers(*description));
    EXPECT_EQ(description->characteristics().GetI32s(
                      ANDROID_CONTROL_AVAILABLE_HIGH_SPEED_VIDEO_CONFIGURATIONS),
              (std::vector<int32_t>{1920, 1080, 30,  120, 4, 1920, 1080, 120, 120, 4,
                                    1280, 720,  30,  120, 4, 1280, 720,  120, 120, 4,
                                    1280, 720,  30,  240, 8, 1280, 720,  240, 240, 8}));
    // Not for normal sessions.
    for (const auto& range : description->fps_ranges()) EXPECT_LE(range[1], 60);

    auto software = CameraDescription::Create(HighSpeedCamera(/*hardware_isp=*/false));
    ASSERT_NE(software, nullptr);
    EXPECT_FALSE(offers(*software));
}

TEST(PlanStreamsTest, HighSpeed) {
    auto description = CameraDescription::Create(HighSpeedCamera());
    ASSERT_NE(description, nullptr);
    const auto plan = [&](std::vector<Stream> streams) {
        auto config = Config(std::move(streams));
        config.operationMode = StreamConfigurationMode::CONSTRAINED_HIGH_SPEED_MODE;
        std::string why;
        auto mode = description->PlanStreams(config, &why);
        EXPECT_NE(mode.has_value(), !why.empty());
        return mode;
    };
    const auto stream = [](int id, int width, int height) {
        return MakeStream(id, width, height, PixelFormat::IMPLEMENTATION_DEFINED);
    };
    auto mode = plan({stream(0, 1280, 720), stream(1, 1280, 720)});
    ASSERT_TRUE(mode.has_value());
    EXPECT_EQ(mode->size, (Size{1920, 1080}));
    EXPECT_TRUE(plan({stream(0, 1920, 1080)}).has_value());
    EXPECT_FALSE(plan({stream(0, 1920, 1080), stream(1, 1280, 720)}).has_value());
    EXPECT_FALSE(plan({stream(0, 640, 480)}).has_value());
    EXPECT_FALSE(
            plan({stream(0, 1280, 720), stream(1, 1280, 720), stream(2, 1280, 720)}).has_value());
    EXPECT_FALSE(plan({MakeStream(0, 1280, 720, PixelFormat::YCBCR_420_888)}).has_value());
}

TEST(PlanStreamsTest, AdvertisedRgb) {
    CameraCandidate candidate = Webcam();
    candidate.advertise_rgb = true;
    auto description = CameraDescription::Create(candidate);
    ASSERT_NE(description, nullptr);
    std::string why;
    EXPECT_TRUE(
            description
                    ->PlanStreams(Config({MakeStream(0, 640, 480, PixelFormat::RGBA_8888)}), &why)
                    .has_value())
            << why;
    const auto configs =
            description->characteristics().GetI32s(ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS);
    bool found = false;
    for (size_t i = 0; i < configs.size(); i += 4) {
        found |= configs[i] == static_cast<int32_t>(PixelFormat::RGBA_8888);
    }
    EXPECT_TRUE(found);
}

TEST(CameraDescriptionTest, Upscaled4k) {
    const auto make = [](bool gpu_scaling, bool hardware_isp) {
        CameraCandidate candidate = IspCamera();
        FormatDescription raw;
        raw.fourcc = V4L2_PIX_FMT_SRGGB10P;
        FrameSize full = {5760, 4312, {{1, 30}}};
        FrameSize binned = {2880, 2154, {{1, 30}}};
        binned.field = {0, 0, 1, 0.999};
        FrameSize binned169 = {2880, 1620, {{1, 60}}};
        binned169.field = {0.003, 0.12, 0.997, 0.7514};
        raw.sizes = {full, binned, binned169};
        candidate.formats = {raw};
        candidate.gpu_scaling = gpu_scaling;
        auto pipeline = std::make_shared<MediaPipeline>();
        if (hardware_isp) pipeline->isp_paths.emplace_back();
        candidate.pipeline = pipeline;
        return CameraDescription::Create(candidate);
    };

    for (const auto& off : {make(false, true), make(true, false)}) {
        ASSERT_NE(off, nullptr);
        EXPECT_FALSE(off->planner().IsOutputSize({3840, 2160}));
        std::string why;
        EXPECT_FALSE(off->PlanStreams(
                                Config({MakeStream(0, 3840, 2160,
                                                   PixelFormat::IMPLEMENTATION_DEFINED)}),
                                &why)
                             .has_value());
    }

    auto on = make(true, true);
    ASSERT_NE(on, nullptr);
    EXPECT_TRUE(on->planner().IsOutputSize({3840, 2160}));
    const auto durations = on->characteristics().Find(ANDROID_SCALER_AVAILABLE_MIN_FRAME_DURATIONS);
    ASSERT_TRUE(durations.has_value());
    int64_t uhd_duration = 0;
    for (size_t i = 0; i + 3 < durations->count; i += 4) {
        if (durations->data.i64[i] == static_cast<int64_t>(PixelFormat::IMPLEMENTATION_DEFINED) &&
            durations->data.i64[i + 1] == 3840 && durations->data.i64[i + 2] == 2160) {
            uhd_duration = durations->data.i64[i + 3];
        }
    }
    EXPECT_EQ(uhd_duration, 33'333'333);

    std::string why;
    auto preview = on->PlanStreams(
            Config({MakeStream(0, 3840, 2160, PixelFormat::IMPLEMENTATION_DEFINED),
                    MakeStream(1, 1920, 1080, PixelFormat::IMPLEMENTATION_DEFINED)}),
            &why);
    ASSERT_TRUE(preview.has_value()) << why;
    EXPECT_EQ(preview->size, (Size{2880, 2154}));

    auto still = on->PlanStreams(
            Config({MakeStream(0, 3840, 2160, PixelFormat::BLOB, Dataspace::JFIF)}), &why);
    ASSERT_TRUE(still.has_value()) << why;
    EXPECT_EQ(still->size, (Size{5760, 4312}));

    auto mixed = on->PlanStreams(
            Config({MakeStream(0, 3840, 2160, PixelFormat::IMPLEMENTATION_DEFINED),
                    MakeStream(1, 1920, 1080, PixelFormat::IMPLEMENTATION_DEFINED),
                    MakeStream(2, 1920, 1080, PixelFormat::BLOB, Dataspace::JFIF)}),
            &why);
    ASSERT_TRUE(mixed.has_value()) << why;
}

}  // namespace
}  // namespace aidl::android::hardware::camera::mainline
