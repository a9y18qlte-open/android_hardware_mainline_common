/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#include <linux/videodev2.h>
#include <sys/stat.h>

#include <cstdio>
#include <fstream>
#include <map>
#include <string>
#include <vector>

#include <gtest/gtest.h>
#include <system/camera_metadata.h>

#include "bokeh/Bokeh.h"
#include "device/CameraDescription.h"
#include "device/RequestTemplates.h"
#include "isp/IspTuning.h"
#include "session/RequestSettings.h"
#include "tests/FakeVideoDevice.h"

namespace aidl::android::hardware::camera::mainline {
namespace {

TEST(BokehTest, ParseTuningKeys) {
    const std::string text = R"(
        bokeh_helper /vendor/bin/test_bokeh
        bokeh_depth_camera s5k5e9yx
        bokeh_cal_path /sys/bus/nvmem/devices/2-00580/nvmem
        bokeh_cal_offset 2282
        bokeh_cal_size 512
        bokeh_fov 72.0
    )";
    auto tuning = ParseIspTuning(text, "test.tuning");
    ASSERT_TRUE(tuning.has_value());
    ASSERT_TRUE(tuning->bokeh.has_value());
    EXPECT_EQ(tuning->bokeh->helper, "/vendor/bin/test_bokeh");
    EXPECT_EQ(tuning->bokeh->depth_camera, "s5k5e9yx");
    EXPECT_EQ(tuning->bokeh->cal_path, "/sys/bus/nvmem/devices/2-00580/nvmem");
    EXPECT_EQ(tuning->bokeh->cal_offset, 2282u);
    EXPECT_EQ(tuning->bokeh->cal_size, 512u);
    EXPECT_FLOAT_EQ(tuning->bokeh->fov, 72.0f);

    auto incomplete = ParseIspTuning("bokeh_helper /vendor/bin/test_bokeh\n", "bad.tuning");
    ASSERT_TRUE(incomplete.has_value());
    EXPECT_FALSE(incomplete->bokeh.has_value());
}

TEST(BokehTest, Overrides) {
    BokehConfig cfg;
    cfg.helper = "/vendor/bin/orig";
    cfg.depth_camera = "s5k5e9yx";
    cfg.cal_path = "/sys/orig";
    cfg.cal_offset = 2282;
    cfg.cal_size = 512;
    cfg.fov = 72.0f;

    std::map<std::string, std::string> props = {
            {"vendor.camera.bokeh.helper", "/data/local/tmp/h"},
            {"vendor.camera.bokeh.cal_path", "/data/local/tmp/c.bin"},
    };
    auto getter = [&](const std::string& k) {
        auto it = props.find(k);
        return it == props.end() ? "" : it->second;
    };
    EXPECT_TRUE(ApplyBokehOverrides(&cfg, getter));
    EXPECT_EQ(cfg.helper, "/data/local/tmp/h");
    EXPECT_EQ(cfg.cal_path, "/data/local/tmp/c.bin");
    EXPECT_EQ(cfg.cal_offset, 0u);

    props["vendor.camera.bokeh.cal_offset"] = "0x10";
    EXPECT_TRUE(ApplyBokehOverrides(&cfg, getter));
    EXPECT_EQ(cfg.cal_offset, 16u);

    props["vendor.camera.bokeh.enable"] = "0";
    EXPECT_FALSE(ApplyBokehOverrides(&cfg, getter));
}

TEST(BokehTest, ReadCalibration) {
    const std::string path = ::testing::TempDir() + "bokeh_cal_test.bin";
    {
        std::vector<uint8_t> data(64, 0xff);
        std::ofstream(path, std::ios::binary)
                .write(reinterpret_cast<const char*>(data.data()), data.size());
        std::vector<uint8_t> out;
        EXPECT_FALSE(ReadBokehCalibration(path, 0, 32, &out));
    }
    {
        std::vector<uint8_t> data(64, 0x00);
        data[40] = 0x5a;
        std::ofstream(path, std::ios::binary)
                .write(reinterpret_cast<const char*>(data.data()), data.size());
        std::vector<uint8_t> out;
        EXPECT_FALSE(ReadBokehCalibration(path, 0, 32, &out));
        ASSERT_TRUE(ReadBokehCalibration(path, 16, 32, &out));
        EXPECT_EQ(out.size(), 32u);
        EXPECT_EQ(out[24], 0x5a);
        EXPECT_FALSE(ReadBokehCalibration(path, 48, 32, &out));
    }
    std::remove(path.c_str());
}

TEST(BokehTest, PackUnpackNv21AndAspectCrop) {
    const Rect crop = BokehAspectCrop({2592, 1944}, {1920, 1080});
    EXPECT_EQ(crop.width, 2592);
    EXPECT_EQ(crop.height % 2, 0);
    EXPECT_NEAR(static_cast<double>(crop.width) / crop.height, 16.0 / 9.0, 0.01);

    I420Image src;
    src.Resize(8, 6);
    src.full_range = true;
    for (int y = 0; y < 6; ++y) {
        for (int x = 0; x < 8; ++x) src.y()[y * src.y_stride() + x] = y * 10 + x;
    }
    for (int y = 0; y < 3; ++y) {
        for (int x = 0; x < 4; ++x) {
            src.u()[y * src.uv_stride() + x] = 100 + y * 4 + x;
            src.v()[y * src.uv_stride() + x] = 200 + y * 4 + x;
        }
    }
    const std::vector<uint8_t> nv21 = PackI420ToNv21(src, {2, 2, 4, 4});
    ASSERT_EQ(nv21.size(), 24u);
    EXPECT_EQ(nv21[0], 22);
    EXPECT_EQ(nv21[16], 205);
    EXPECT_EQ(nv21[17], 105);

    I420Image dst;
    ASSERT_TRUE(UnpackNv21ToI420(nv21.data(), nv21.size(), {4, 4}, true, &dst));
    EXPECT_TRUE(dst.full_range);
    EXPECT_EQ(dst.y()[0], 22);
    EXPECT_EQ(dst.v()[0], 205);
    EXPECT_EQ(dst.u()[0], 105);
}

TEST(BokehTest, MaxSizeAndCharacteristics) {
    CameraCandidate candidate;
    candidate.key = "/sys/devices/main";
    candidate.info = FakeVideoDevice::UvcInfo("video0", candidate.key);
    FormatDescription raw;
    raw.fourcc = V4L2_PIX_FMT_SGRBG10P;
    FrameSize full = {5760, 4312, {{1, 30}}};
    FrameSize binned = {2880, 2154, {{1, 30}}};
    binned.field = {0, 0, 1, 0.999};
    FrameSize crop169 = {2880, 1620, {{1, 60}}};
    crop169.field = {0.003, 0.12, 0.997, 0.7514};
    raw.sizes = {full, binned, crop169};
    candidate.formats = {raw};
    candidate.internal = true;
    candidate.facing = Facing::kBack;
    candidate.rotation = 90;

    auto base = CameraDescription::Create(candidate);
    ASSERT_NE(base, nullptr);
    EXPECT_FALSE(base->bokeh().has_value());
    EXPECT_FALSE(base->characteristics()
                         .Find(ANDROID_CONTROL_AVAILABLE_EXTENDED_SCENE_MODE_MAX_SIZES)
                         .has_value());
    EXPECT_EQ(BokehMaxSize(base->planner()), (Size{2880, 2154}));

    BokehInfo info;
    info.helper = "/vendor/bin/test_bokeh";
    info.depth_description = base;
    info.calibration = {1, 2, 3, 4};
    info.max_size = BokehMaxSize(base->planner());
    info.fov = 72.0f;

    auto with = base->WithBokeh(info);
    ASSERT_NE(with, nullptr);
    ASSERT_TRUE(with->bokeh().has_value());
    const Metadata& m = with->characteristics();
    EXPECT_EQ(m.GetI32s(ANDROID_CONTROL_AVAILABLE_EXTENDED_SCENE_MODE_MAX_SIZES),
              (std::vector<int32_t>{ANDROID_CONTROL_EXTENDED_SCENE_MODE_DISABLED, 0, 0,
                                    ANDROID_CONTROL_EXTENDED_SCENE_MODE_BOKEH_STILL_CAPTURE, 2880,
                                    2154}));
    EXPECT_EQ(m.GetFloats(ANDROID_CONTROL_AVAILABLE_EXTENDED_SCENE_MODE_ZOOM_RATIO_RANGES),
              (std::vector<float>{1.0f, 1.0f}));
    const auto modes = m.Find(ANDROID_CONTROL_AVAILABLE_MODES);
    ASSERT_TRUE(modes.has_value());
    EXPECT_NE(std::find(modes->data.u8, modes->data.u8 + modes->count,
                        ANDROID_CONTROL_MODE_USE_EXTENDED_SCENE_MODE),
              modes->data.u8 + modes->count);
    const auto session_keys = m.GetI32s(ANDROID_REQUEST_AVAILABLE_SESSION_KEYS);
    EXPECT_NE(std::find(session_keys.begin(), session_keys.end(),
                        ANDROID_CONTROL_EXTENDED_SCENE_MODE),
              session_keys.end());

    auto tmpl = BuildRequestTemplate(*with, device::RequestTemplate::PREVIEW);
    ASSERT_TRUE(tmpl.has_value());
    EXPECT_EQ(tmpl->GetU8(ANDROID_CONTROL_EXTENDED_SCENE_MODE),
              ANDROID_CONTROL_EXTENDED_SCENE_MODE_DISABLED);

    Metadata req;
    req.SetU8(ANDROID_CONTROL_MODE, ANDROID_CONTROL_MODE_USE_EXTENDED_SCENE_MODE);
    req.SetU8(ANDROID_CONTROL_EXTENDED_SCENE_MODE,
              ANDROID_CONTROL_EXTENDED_SCENE_MODE_BOKEH_STILL_CAPTURE);
    EXPECT_FALSE(ParseSettings(req, *base).bokeh);
    const RequestSettings parsed = ParseSettings(req, *with);
    EXPECT_TRUE(parsed.bokeh);
    const Metadata res = BuildResult(req, parsed, 100, 1);
    EXPECT_EQ(res.GetU8(ANDROID_CONTROL_MODE), ANDROID_CONTROL_MODE_USE_EXTENDED_SCENE_MODE);
    EXPECT_EQ(res.GetU8(ANDROID_CONTROL_EXTENDED_SCENE_MODE),
              ANDROID_CONTROL_EXTENDED_SCENE_MODE_BOKEH_STILL_CAPTURE);
}

TEST(BokehTest, IpcMissingHelperFailsCleanly) {
    const std::vector<uint8_t> cal(16, 1);
    const std::vector<uint8_t> img(8 * 8 * 3 / 2, 128);
    std::vector<uint8_t> out;
    EXPECT_FALSE(RunBokehIpc("/nonexistent/bokeh_helper", cal, img.data(), {8, 8}, img.data(),
                             {8, 8}, {8, 8}, {8, 8}, 4, 4, 70, 72.0f, 0, &out, 1000));
}

}  // namespace
}  // namespace aidl::android::hardware::camera::mainline