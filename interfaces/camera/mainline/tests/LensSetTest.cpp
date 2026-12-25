/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#include <algorithm>
#include <cmath>
#include <string>

#include <linux/videodev2.h>

#include <aidl/android/hardware/camera/metadata/RequestAvailableDynamicRangeProfilesMap.h>
#include <aidl/android/hardware/graphics/common/PixelFormat.h>
#include <android-base/file.h>
#include <gtest/gtest.h>

#include "device/LensSet.h"
#include "session/RequestSettings.h"
#include "tests/FakeVideoDevice.h"

namespace aidl::android::hardware::camera::mainline {
namespace {

using metadata::RequestAvailableDynamicRangeProfilesMap;

std::shared_ptr<const CameraDescription> Camera(const std::string& name, Size size,
                                                const std::string& optics,
                                                const std::string& more = "",
                                                std::vector<FrameSize> fast = {}) {
    TemporaryFile tuning;
    ::android::base::WriteStringToFile("lens " + optics + "\n" + more, tuning.path);
    CameraCandidate candidate;
    candidate.key = name;
    candidate.info = FakeVideoDevice::UvcInfo("video0", candidate.key);
    FormatDescription raw;
    raw.fourcc = V4L2_PIX_FMT_SRGGB10P;
    raw.sizes = {{static_cast<uint32_t>(size.width), static_cast<uint32_t>(size.height), {{1, 30}}}};
    if (!fast.empty()) {
        raw.sizes.insert(raw.sizes.end(), fast.begin(), fast.end());
        auto pipeline = std::make_shared<MediaPipeline>();
        pipeline->isp_paths.emplace_back();
        candidate.pipeline = pipeline;
    }
    candidate.formats = {raw};
    candidate.internal = true;
    candidate.properties.tuning = tuning.path;
    return CameraDescription::Create(candidate);
}

std::shared_ptr<const LensSet> Lenses() {
    // Half of the tangents: 0.5, 1 and 0.25.
    return LensSet::Create({{"0", Camera("main", {4000, 3000}, "4 1.7 53.1301")},
                            {"2", Camera("wide", {3200, 2400}, "2 2.4 90")},
                            {"3", Camera("tele", {3600, 2700}, "8 2.4 28.0725")}});
}

TEST(LensSetTest, ZoomRatios) {
    const auto lenses = Lenses();
    ASSERT_NE(lenses, nullptr);
    ASSERT_EQ(lenses->lenses().size(), 3u);
    EXPECT_EQ((*lenses)[0].id, "2");
    EXPECT_EQ((*lenses)[1].id, "0");
    EXPECT_EQ((*lenses)[2].id, "3");
    EXPECT_EQ(lenses->main(), 1u);
    EXPECT_NEAR((*lenses)[0].zoom, 0.5f, 1e-3);
    EXPECT_NEAR((*lenses)[1].zoom, 1.0f, 1e-6);
    EXPECT_NEAR((*lenses)[2].zoom, 2.0f, 1e-3);
    EXPECT_NEAR(lenses->max_zoom(), 2.0f * (*lenses)[2].description->max_zoom(), 0.1);
    // The same field of view twice, or one lens only, is nothing to choose from.
    const auto main = Camera("main", {4000, 3000}, "4 1.7 53");
    EXPECT_EQ(LensSet::Create({{"0", main}, {"1", main}}), nullptr);
    EXPECT_EQ(LensSet::Create({{"0", main}}), nullptr);
}

TEST(LensSetTest, Choose) {
    const auto lenses = Lenses();
    ASSERT_NE(lenses, nullptr);
    EXPECT_EQ(lenses->Choose(0.3f), 0u);
    EXPECT_EQ(lenses->Choose(0.99f), 0u);
    EXPECT_EQ(lenses->Choose(1.0f), 1u);
    EXPECT_EQ(lenses->Choose(1.9f), 1u);
    EXPECT_EQ(lenses->Choose(2.0f), 2u);
    EXPECT_EQ(lenses->Choose(9.0f), 2u);
}

TEST(LensSetTest, Standby) {
    const auto lenses = Lenses();
    ASSERT_NE(lenses, nullptr);
    EXPECT_EQ(lenses->Standby(0.5f, 0, {}), 1u);
    EXPECT_EQ(lenses->Standby(5.0f, 2, {}), 1u);
    EXPECT_EQ(lenses->Standby(1.0f, 1, {}), 0u);
    EXPECT_EQ(lenses->Standby(1.8f, 1, {}), 2u);
    // Not back and forth between them.
    EXPECT_EQ(lenses->Standby(1.44f, 1, 0), 0u);
    EXPECT_EQ(lenses->Standby(1.39f, 1, 2), 2u);
    // The one that has to take over.
    EXPECT_EQ(lenses->Standby(0.6f, 1, 2), 0u);
    EXPECT_EQ(lenses->Standby(3.0f, 1, 0), 2u);
    EXPECT_EQ(lenses->Standby(3.0f, 0, 1), 2u);
}

TEST(LensSetTest, SettingsByZoomRatio) {
    const auto lenses = Lenses();
    ASSERT_NE(lenses, nullptr);
    Metadata settings;
    settings.SetFloat(ANDROID_CONTROL_ZOOM_RATIO, 1.0f);
    settings.Set(ANDROID_SCALER_CROP_REGION, std::vector<int32_t>{0, 0, 4000, 3000});
    EXPECT_NEAR(lenses->Zoom(settings), 1.0f, 1e-3);
    // The wide lens shows the middle.
    Metadata wide = lenses->SettingsFor(settings, 0);
    EXPECT_EQ(wide.GetFloat(ANDROID_CONTROL_ZOOM_RATIO), 1.0f);
    EXPECT_EQ(wide.GetI32s(ANDROID_SCALER_CROP_REGION),
              (std::vector<int32_t>{800, 600, 1600, 1200}));
    // The narrow one can not see that much.
    EXPECT_EQ(lenses->SettingsFor(settings, 2).GetI32s(ANDROID_SCALER_CROP_REGION),
              (std::vector<int32_t>{0, 0, 3600, 2700}));

    settings.SetFloat(ANDROID_CONTROL_ZOOM_RATIO, 0.5f);
    EXPECT_NEAR(lenses->Zoom(settings), 0.5f, 1e-3);
    EXPECT_EQ(lenses->SettingsFor(settings, 0).GetI32s(ANDROID_SCALER_CROP_REGION),
              (std::vector<int32_t>{0, 0, 3200, 2400}));

    // Regions are relative to the output then.
    settings.SetFloat(ANDROID_CONTROL_ZOOM_RATIO, 4.0f);
    settings.Set(ANDROID_CONTROL_AE_REGIONS, std::vector<int32_t>{0, 0, 2000, 1500, 1000});
    const Metadata tele = lenses->SettingsFor(settings, 2);
    EXPECT_EQ(tele.GetI32s(ANDROID_SCALER_CROP_REGION),
              (std::vector<int32_t>{900, 675, 1800, 1350}));
    EXPECT_EQ(tele.GetI32s(ANDROID_CONTROL_AE_REGIONS),
              (std::vector<int32_t>{900, 675, 1800, 1350, 1000}));
}

TEST(LensSetTest, SettingsByCropRegion) {
    const auto lenses = Lenses();
    ASSERT_NE(lenses, nullptr);
    Metadata settings;
    settings.Set(ANDROID_SCALER_CROP_REGION, std::vector<int32_t>{1500, 1125, 1000, 750});
    settings.Set(ANDROID_CONTROL_AF_REGIONS, std::vector<int32_t>{1500, 1125, 2000, 1500, 1});
    EXPECT_NEAR(lenses->Zoom(settings), 4.0f, 1e-3);
    const Metadata tele = lenses->SettingsFor(settings, 2);
    EXPECT_EQ(tele.GetI32s(ANDROID_SCALER_CROP_REGION),
              (std::vector<int32_t>{900, 675, 1800, 1350}));
    // Of the array: the upper left quarter of the crop region.
    EXPECT_EQ(tele.GetI32s(ANDROID_CONTROL_AF_REGIONS),
              (std::vector<int32_t>{900, 675, 1800, 1350, 1}));
}

TEST(LensSetTest, Distortion) {
    // Things are as large as with a lens of 1.5 times the field of view, but it
    // sees twice as much.
    const auto lenses = LensSet::Create(
            {{"0", Camera("main", {4000, 3000}, "4 1.7 53.1301")},
             {"2", Camera("wide", {3200, 2400}, "2 2.4 90", "magnification 0.66667\n")}});
    ASSERT_NE(lenses, nullptr);
    EXPECT_NEAR(lenses->min_zoom(), 0.5f, 1e-3);
    const auto width = [&](float zoom) {
        Metadata settings;
        settings.SetFloat(ANDROID_CONTROL_ZOOM_RATIO, zoom);
        return lenses->SettingsFor(settings, 0).GetI32s(ANDROID_SCALER_CROP_REGION)[2];
    };
    EXPECT_NEAR(width(1.0f), 2133, 2);
    EXPECT_EQ(width(0.5f), 3200);
    EXPECT_GT(width(0.7f), 2133);
    EXPECT_LT(width(0.7f), 3200);
}

TEST(LensSetTest, Align) {
    const auto lenses = Lenses();
    ASSERT_NE(lenses, nullptr);
    const auto crop = [&](float zoom, size_t lens) {
        Metadata settings;
        settings.SetFloat(ANDROID_CONTROL_ZOOM_RATIO, zoom);
        return lenses->SettingsFor(settings, lens).GetI32s(ANDROID_SCALER_CROP_REGION);
    };
    // The tele lens looks 2% of the main one's field of view to the left.
    lenses->Align(1, 2, 2.0f, 0.04, 0.0);
    // It shows the same as before, the main lens follows.
    EXPECT_EQ(crop(2.0f, 2)[0], 0);
    EXPECT_NEAR(crop(2.0f, 1)[0], 1000 - 80, 2);
    EXPECT_NEAR(crop(std::sqrt(2.0f), 1)[0], (4000 - 4000 / std::sqrt(2.0)) / 2 - 40, 2);
    EXPECT_NEAR(crop(1.001f, 1)[0], 2, 1);
    EXPECT_EQ(crop(4.0f, 2)[0], 900);
    // The other way round it is the same.
    lenses->Align(2, 1, 2.0f, -0.04, 0.0);
    EXPECT_NEAR(crop(2.0f, 1)[0], 1000 - 120, 2);
}

TEST(LensSetTest, LogicalDescription) {
    const auto lenses = Lenses();
    ASSERT_NE(lenses, nullptr);
    const auto logical = CameraDescription::CreateLogical(lenses);
    ASSERT_NE(logical, nullptr);
    const Metadata& m = logical->characteristics();
    const auto range = m.GetFloats(ANDROID_CONTROL_ZOOM_RATIO_RANGE);
    ASSERT_EQ(range.size(), 2u);
    EXPECT_NEAR(range[0], 0.5f, 1e-3);
    EXPECT_GT(range[1], 8.0f);
    const auto ids = m.Find(ANDROID_LOGICAL_MULTI_CAMERA_PHYSICAL_IDS);
    ASSERT_TRUE(ids.has_value());
    EXPECT_EQ(std::vector<uint8_t>(ids->data.u8, ids->data.u8 + ids->count),
              (std::vector<uint8_t>{'2', 0, '0', 0, '3', 0}));
    const auto capabilities = m.Find(ANDROID_REQUEST_AVAILABLE_CAPABILITIES);
    ASSERT_TRUE(capabilities.has_value());
    const uint8_t* end = capabilities->data.u8 + capabilities->count;
    EXPECT_NE(std::find(capabilities->data.u8, end,
                        ANDROID_REQUEST_AVAILABLE_CAPABILITIES_LOGICAL_MULTI_CAMERA),
              end);
    EXPECT_EQ(logical->active_array(), (Size{4000, 3000}));

    Metadata settings;
    settings.SetFloat(ANDROID_CONTROL_ZOOM_RATIO, 0.7f);
    EXPECT_EQ(ParseSettings(settings, *logical).result_zoom_ratio, 0.7f);
    EXPECT_EQ(ParseSettings(settings, *(*lenses)[1].description).result_zoom_ratio, 1.0f);
}

TEST(LensSetTest, OnlyFrameRatesOfAllLenses) {
    const auto main = Camera("main", {4000, 3000}, "4 1.7 53.1301", "",
                             {{2880, 1620, {{1, 60}}}, {1920, 1080, {{1, 120}}}});
    ASSERT_NE(main, nullptr);
    EXPECT_EQ(main->fps_ranges().back()[1], 60);
    EXPECT_FALSE(main->high_speed_outputs().empty());
    const auto lenses =
            LensSet::Create({{"0", main}, {"2", Camera("wide", {3200, 2400}, "2 2.4 90")}});
    ASSERT_NE(lenses, nullptr);
    const auto logical = CameraDescription::CreateLogical(lenses);
    ASSERT_NE(logical, nullptr);
    EXPECT_EQ(logical->fps_ranges().back()[1], 30);
    EXPECT_TRUE(logical->high_speed_outputs().empty());
    const Metadata& m = logical->characteristics();
    EXPECT_FALSE(m.Has(ANDROID_CONTROL_AVAILABLE_HIGH_SPEED_VIDEO_CONFIGURATIONS));
    for (const int32_t rate : m.GetI32s(ANDROID_CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES)) {
        EXPECT_LE(rate, 30);
    }
    const auto durations = m.Find(ANDROID_SCALER_AVAILABLE_MIN_FRAME_DURATIONS);
    ASSERT_TRUE(durations.has_value());
    for (size_t i = 3; i < durations->count; i += 4) {
        EXPECT_GE(durations->data.i64[i], 33'333'333);
    }
    // The main camera itself keeps them.
    EXPECT_TRUE(main->characteristics().Has(
            ANDROID_CONTROL_AVAILABLE_HIGH_SPEED_VIDEO_CONFIGURATIONS));
}

TEST(LensSetTest, PlansStreamsOfSingleLenses) {
    const auto lenses = Lenses();
    ASSERT_NE(lenses, nullptr);
    const auto logical = CameraDescription::CreateLogical(lenses);
    ASSERT_NE(logical, nullptr);
    const auto supported = [&](const CameraDescription& camera,
                               const std::vector<std::string>& ids) {
        device::StreamConfiguration config;
        for (const auto& id : ids) {
            device::Stream stream;
            stream.id = static_cast<int32_t>(config.streams.size());
            stream.streamType = device::StreamType::OUTPUT;
            stream.width = 640;
            stream.height = 480;
            stream.format = ::aidl::android::hardware::graphics::common::PixelFormat::YCBCR_420_888;
            stream.physicalCameraId = id;
            stream.dynamicRangeProfile = RequestAvailableDynamicRangeProfilesMap::
                    ANDROID_REQUEST_AVAILABLE_DYNAMIC_RANGE_PROFILES_MAP_STANDARD;
            stream.colorSpace = -1;
            config.streams.push_back(stream);
        }
        std::string why;
        return camera.PlanStreams(config, &why).has_value();
    };
    EXPECT_TRUE(supported(*logical, {""}));
    EXPECT_TRUE(supported(*logical, {"", "3"}));
    EXPECT_TRUE(supported(*logical, {"0", "2"}));
    EXPECT_FALSE(supported(*logical, {"0", "2", "3"}));
    EXPECT_FALSE(supported(*logical, {"1"}));
    EXPECT_FALSE(supported(*(*lenses)[1].description, {"0"}));
}

}  // namespace
}  // namespace aidl::android::hardware::camera::mainline
