/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#include "isp/HardwareIsp.h"

#include <linux/media-bus-format.h>
#include <linux/media.h>
#include <linux/videodev2.h>

#include <algorithm>
#include <cstring>

#include <gtest/gtest.h>

#include "provider/MediaPipeline.h"
#include "session/CaptureStream.h"
#include "session/PipelineController.h"
#include "tests/FakeMedia.h"
#include "tests/FakeVideoDevice.h"

namespace aidl::android::hardware::camera::mainline {
namespace {

constexpr uint32_t kEnabled = MEDIA_LNK_FL_ENABLED;
constexpr uint32_t kImmutable = MEDIA_LNK_FL_IMMUTABLE;
constexpr uint32_t kWidth = 64;
constexpr uint32_t kHeight = 48;

template <typename T>
std::vector<T> Values(const std::vector<uint8_t>& payload) {
    std::vector<T> values(payload.size() / sizeof(T));
    std::memcpy(values.data(), payload.data(), values.size() * sizeof(T));
    return values;
}

// Sensor -> CSIPHY -> CSID -> ISPIF 0 or 1 -> PIX or RDI. An ISPIF only feeds
// one of them at a time, while the CSID can feed both ISPIFs.
class HardwareIspTest : public ::testing::Test {
  protected:
    void SetUp() override {
        constexpr uint32_t kStage = MEDIA_ENT_F_PROC_VIDEO_PIXEL_FORMATTER;
        const uint32_t sensor =
                graph_.AddEntity("imx576", MEDIA_ENT_F_CAM_SENSOR, "/dev/v4l-subdev10", 0, 1);
        const uint32_t csiphy = graph_.AddEntity("csiphy0", kStage, "/dev/v4l-subdev0", 1, 1);
        const uint32_t csid = graph_.AddEntity("csid0", kStage, "/dev/v4l-subdev1", 1, 1);
        const uint32_t ispif0 = graph_.AddEntity("ispif0", kStage, "/dev/v4l-subdev2", 1, 1);
        const uint32_t ispif1 = graph_.AddEntity("ispif1", kStage, "/dev/v4l-subdev3", 1, 1);
        const uint32_t rdi = graph_.AddEntity("rdi0", kStage, "/dev/v4l-subdev4", 1, 1);
        const uint32_t pix = graph_.AddEntity("pix", kStage, kPix, 1, 1);
        const uint32_t raw = graph_.AddEntity("video0", MEDIA_ENT_F_IO_V4L, "/dev/video0", 1, 0);
        const uint32_t image = graph_.AddEntity("video3", MEDIA_ENT_F_IO_V4L, "/dev/video3", 1, 0);
        graph_.AddLink(sensor, 0, csiphy, 0, kEnabled | kImmutable);
        graph_.AddLink(csiphy, 1, csid, 0, 0);
        csid_ispif0_ = graph_.AddLink(csid, 1, ispif0, 0, 0);
        csid_ispif1_ = graph_.AddLink(csid, 1, ispif1, 0, 0);
        graph_.AddLink(ispif0, 1, pix, 0, 0);
        graph_.AddLink(ispif1, 1, rdi, 0, 0);
        ispif1_pix_ = graph_.AddLink(ispif1, 1, pix, 0, 0);
        graph_.AddLink(ispif0, 1, rdi, 0, 0);
        graph_.SetExclusiveSource(ispif0);
        graph_.SetExclusiveSource(ispif1);
        graph_.AddLink(rdi, 1, raw, 0, kEnabled | kImmutable);
        graph_.AddLink(pix, 1, image, 0, kEnabled | kImmutable);

        auto& subdev = graph_.SubDevice("/dev/v4l-subdev10");
        subdev.codes[0] = {MEDIA_BUS_FMT_SRGGB10_1X10};
        subdev.sizes[{0, MEDIA_BUS_FMT_SRGGB10_1X10}] = {{kWidth, kHeight, {{1, 30}}}};
        FormatDescription format;
        format.fourcc = V4L2_PIX_FMT_SRGGB10;
        graph_.SetVideoFormats("/dev/video0", MEDIA_BUS_FMT_SRGGB10_1X10, {format});
        format.fourcc = HardwareIsp::kOutputFormat;
        graph_.SetVideoFormats("/dev/video3", HardwareIsp::kOutputCode, {format});
        for (const uint32_t id :
             {HardwareIsp::kBlackLevel, HardwareIsp::kWhiteBalance, HardwareIsp::kColorMatrix,
              HardwareIsp::kGamma, HardwareIsp::kLensShading, uint32_t{V4L2_CID_SATURATION}}) {
            graph_.SubDevice(kPix).controls[id] = 0;
        }

        raw_->frames = {std::vector<uint8_t>(kWidth * kHeight * 2, 1)};
        // Half size, with a luma the software ISP would not make.
        image_->frames = {std::vector<uint8_t>(32 * 24 * 3 / 2, 77)};
    }

    DeviceOpeners Openers() {
        DeviceOpeners open = graph_.Openers();
        open.video = [this, base = open.video](const std::string& path)
                -> ::android::base::Result<std::unique_ptr<VideoDevice>> {
            VideoDeviceInfo info;
            info.path = path;
            info.name = path;
            if (discovering_) return base(path);
            return std::make_unique<FakeVideoDevice>(info, std::vector<FormatDescription>{},
                                                     path == "/dev/video3" ? image_ : raw_);
        };
        return open;
    }

    std::shared_ptr<const MediaPipeline> Discover(bool hardware_isp = true) {
        discovering_ = true;
        auto open = Openers();
        auto media = open.media("/dev/media0");
        EXPECT_TRUE(media.ok());
        auto cameras = DiscoverMediaCameras(media->get(), open, true, true, hardware_isp);
        discovering_ = false;
        EXPECT_EQ(cameras.size(), 1u);
        return cameras.empty() ? nullptr : cameras[0].pipeline;
    }

    std::unique_ptr<CaptureStream> Stream() {
        auto open = Openers();
        auto controller = PipelineController::Open(Discover(), open);
        EXPECT_TRUE(controller.ok());
        auto stream = std::make_unique<CaptureStream>(std::move(*open.video("/dev/video0")),
                                                      std::move(*controller), IspTuning{},
                                                      Size{kWidth, kHeight});
        CapturePlan plan;
        plan.mode = {V4L2_PIX_FMT_SRGGB10, {kWidth, kHeight}, false, {{1, 30}}};
        plan.scale = SoftIsp::kHalf;
        stream->Configure(plan, CapturePlan{plan.mode, SoftIsp::kFull});
        return stream;
    }

    static RequestSettings Settings() {
        RequestSettings settings;
        settings.region = {0, 0, kWidth, kHeight};
        settings.fps_range = {30, 30};
        return settings;
    }

    bool LinkEnabled(uint32_t id) const {
        for (const auto& link : graph_.topology().links) {
            if (link.id == id) return (link.flags & MEDIA_LNK_FL_ENABLED) != 0;
        }
        return false;
    }

    static constexpr const char* kPix = "/dev/v4l-subdev5";
    FakeMediaGraph graph_;
    bool discovering_ = false;
    std::shared_ptr<FakeVideoDevice::Stream> raw_ = std::make_shared<FakeVideoDevice::Stream>();
    std::shared_ptr<FakeVideoDevice::Stream> image_ = std::make_shared<FakeVideoDevice::Stream>();
    uint32_t csid_ispif0_, csid_ispif1_, ispif1_pix_;
};

TEST_F(HardwareIspTest, Discovery) {
    const auto pipeline = Discover();
    ASSERT_NE(pipeline, nullptr);
    EXPECT_EQ(pipeline->video_node, "/dev/video0");
    // Off the ISPIF, and off the CSID.
    ASSERT_EQ(pipeline->isp_paths.size(), 2u);
    EXPECT_EQ(pipeline->isp_paths[0].shared, 3u);
    EXPECT_EQ(pipeline->isp_paths[1].shared, 2u);
    for (const auto& path : pipeline->isp_paths) {
        EXPECT_EQ(path.video_node, "/dev/video3");
        EXPECT_EQ(path.hops[path.isp].sink_subdev, kPix);
    }
    EXPECT_TRUE(graph_.link_changes().empty());

    EXPECT_TRUE(Discover(false)->isp_paths.empty());
    // A driver without the controls.
    graph_.SubDevice(kPix).controls.clear();
    EXPECT_TRUE(Discover()->isp_paths.empty());
}

TEST_F(HardwareIspTest, Pipeline) {
    auto controller = PipelineController::Open(Discover(), Openers());
    ASSERT_TRUE(controller.ok());
    ASSERT_TRUE((*controller)->Configure(V4L2_PIX_FMT_SRGGB10, {kWidth, kHeight}).ok());
    EXPECT_TRUE(LinkEnabled(csid_ispif0_));
    EXPECT_FALSE(LinkEnabled(csid_ispif1_));

    auto size = (*controller)->ConfigureIsp({32, 24});
    ASSERT_TRUE(size.ok()) << size.error().message();
    EXPECT_EQ(*size, (Size{32, 24}));
    EXPECT_TRUE(LinkEnabled(csid_ispif1_));
    EXPECT_TRUE(LinkEnabled(csid_ispif0_));
    const auto& pix = graph_.SubDevice(kPix).formats;
    EXPECT_EQ(pix.at(0).code, uint32_t{MEDIA_BUS_FMT_SRGGB10_1X10});
    EXPECT_EQ(pix.at(0).width, kWidth);
    EXPECT_EQ(pix.at(1).code, HardwareIsp::kOutputCode);
    EXPECT_EQ(pix.at(1).width, 32u);

    // The next configuration starts without the branch.
    ASSERT_TRUE((*controller)->Configure(V4L2_PIX_FMT_SRGGB10, {kWidth, kHeight}).ok());
    EXPECT_FALSE(LinkEnabled(csid_ispif1_));
    ASSERT_TRUE((*controller)->ConfigureIsp({32, 24}).ok());
    (*controller)->DisableIsp();
    EXPECT_FALSE(LinkEnabled(csid_ispif1_));
    EXPECT_FALSE(LinkEnabled(ispif1_pix_));
}

TEST_F(HardwareIspTest, Settings) {
    IspTuning tuning;
    tuning.black_level = 64;
    tuning.ccm = {1.504f, -0.252f, -0.252f, 0, 1, 0, 0, 0, 1};
    LensShading shading;
    shading.columns = 2;
    shading.rows = 2;
    // Twice the gain at the right edge, red half of it.
    shading.gains[0] = {0.5f, 1.0f, 0.5f, 1.0f};
    for (int color = 1; color < 4; ++color) shading.gains[color] = {1.0f, 2.0f, 1.0f, 2.0f};
    tuning.lens_shading = shading;

    auto device = Openers().subdev(kPix);
    ASSERT_TRUE(device.ok());
    ASSERT_TRUE(HardwareIsp::IsSupported(device->get()));
    HardwareIsp isp(device->get(), tuning);
    IspParams params;
    params.red_gain = 2.0;
    ASSERT_TRUE(isp.Start(params));

    auto& state = graph_.SubDevice(kPix);
    EXPECT_EQ(state.controls[HardwareIsp::kBlackLevel], 64);
    EXPECT_EQ(state.controls[V4L2_CID_SATURATION], 128);

    const auto ccm = Values<int32_t>(state.payloads[HardwareIsp::kColorMatrix]);
    ASSERT_EQ(ccm.size(), 9u);
    EXPECT_EQ(ccm[0] + ccm[1] + ccm[2], 128);
    EXPECT_EQ(ccm[4], 128);

    const auto gamma = Values<uint16_t>(state.payloads[HardwareIsp::kGamma]);
    ASSERT_EQ(gamma.size(), 513u);
    EXPECT_EQ(gamma.front(), 0);
    EXPECT_EQ(gamma.back(), 16383);
    EXPECT_TRUE(std::is_sorted(gamma.begin(), gamma.end()));

    // The lowest gain (0.5) becomes 1, and white balance makes up for it.
    // The driver keeps white at full scale, so the black level does not count.
    const auto lsc = Values<uint16_t>(state.payloads[HardwareIsp::kLensShading]);
    ASSERT_EQ(lsc.size(), 4u * 17 * 13);
    EXPECT_EQ(lsc[0], 1024);
    EXPECT_EQ(lsc[8], 1536);
    EXPECT_EQ(lsc[16], 2048);
    EXPECT_EQ(lsc[221], 2048);
    EXPECT_EQ(lsc[221 + 16], 4096);
    EXPECT_EQ(Values<uint16_t>(state.payloads[HardwareIsp::kWhiteBalance]),
              (std::vector<uint16_t>{128, 64, 64}));

    params.digital_gain = 2.0;
    ASSERT_TRUE(isp.Apply(params));
    EXPECT_EQ(Values<uint16_t>(state.payloads[HardwareIsp::kWhiteBalance]),
              (std::vector<uint16_t>{256, 128, 128}));
}

TEST_F(HardwareIspTest, FastPlan) {
    auto open = Openers();
    auto controller = PipelineController::Open(Discover(), open);
    ASSERT_TRUE(controller.ok());
    CaptureStream stream(std::move(*open.video("/dev/video0")), std::move(*controller),
                         IspTuning{}, Size{kWidth, kHeight});
    CapturePlan normal;
    normal.mode = {V4L2_PIX_FMT_SRGGB10, {kWidth, kHeight}, false, {{1, 30}}};
    normal.scale = SoftIsp::kHalf;
    CapturePlan fast = normal;
    fast.mode.size.height = kHeight - 16;
    fast.mode.intervals = {{1, 60}};
    fast.image = {48, 24};
    stream.Configure(normal, std::nullopt, fast);

    ASSERT_TRUE(stream.Prepare(Settings()).ok());
    EXPECT_EQ(raw_->format->height, static_cast<uint32_t>(kHeight));
    EXPECT_EQ(image_->format->width, 32u);
    RequestSettings settings = Settings();
    settings.fps_range = {60, 60};
    ASSERT_TRUE(stream.Prepare(settings).ok());
    EXPECT_EQ(raw_->format->height, static_cast<uint32_t>(kHeight - 16));
    EXPECT_EQ(image_->format->width, 48u);
    ASSERT_TRUE(stream.Prepare(Settings()).ok());
    EXPECT_EQ(raw_->format->height, static_cast<uint32_t>(kHeight));
}

TEST(CropShadingTest, Center) {
    LensShading shading;
    shading.columns = 5;
    shading.rows = 5;
    for (auto& gains : shading.gains) {
        for (int row = 0; row < 5; ++row) {
            for (int column = 0; column < 5; ++column) gains.push_back(1.0f + row + column * 0.1f);
        }
    }
    EXPECT_EQ(CropShading(shading, {}).gains, shading.gains);
    const LensShading cropped = CropShading(shading, {0.25, 0.5, 0.5, 0.5});
    ASSERT_TRUE(cropped.Valid());
    EXPECT_FLOAT_EQ(cropped.gains[0][0], 3.1f);
    EXPECT_FLOAT_EQ(cropped.gains[0][1], 3.15f);
    EXPECT_FLOAT_EQ(cropped.gains[0][24], 5.3f);
}

TEST_F(HardwareIspTest, Look) {
    IspTuning tuning;
    LensShading shading;
    shading.columns = 2;
    shading.rows = 2;
    for (auto& gains : shading.gains) gains = {1.0f, 2.0f, 1.0f, 2.0f};
    tuning.lens_shading = shading;
    auto device = Openers().subdev(kPix);
    ASSERT_TRUE(device.ok());
    HardwareIsp isp(device->get(), tuning);
    EXPECT_EQ(isp.ParamsAt(0), nullptr);
    IspParams params;
    ASSERT_TRUE(isp.Start(params));
    auto& state = graph_.SubDevice(kPix);
    const auto gamma = state.payloads[HardwareIsp::kGamma];
    const auto lsc = state.payloads[HardwareIsp::kLensShading];

    params.look.ccm = {0, 1, 0, 1, 0, 0, 0, 0, 1};
    params.look.curves.fill({0.0f, 0.0f, 1.0f, 0.5f});
    params.look.shading = false;
    ASSERT_TRUE(isp.Apply(params));
    EXPECT_EQ(Values<int32_t>(state.payloads[HardwareIsp::kColorMatrix]),
              (std::vector<int32_t>{0, 128, 0, 128, 0, 0, 0, 0, 128}));
    EXPECT_EQ(Values<uint16_t>(state.payloads[HardwareIsp::kGamma]).back(), 8192);
    EXPECT_EQ(Values<uint16_t>(state.payloads[HardwareIsp::kLensShading]),
              std::vector<uint16_t>(4 * 17 * 13, 1024));
    ASSERT_NE(isp.ParamsAt(INT64_MAX), nullptr);
    EXPECT_EQ(*isp.ParamsAt(INT64_MAX), params);
    EXPECT_EQ(*isp.ParamsAt(0), IspParams{});

    ASSERT_TRUE(isp.Apply(IspParams{}));
    EXPECT_EQ(state.payloads[HardwareIsp::kGamma], gamma);
    EXPECT_EQ(state.payloads[HardwareIsp::kLensShading], lsc);

    // Hot pixel mode alone does not re-upload look tables to the hardware ISP.
    state.payloads.clear();
    IspParams hp;
    hp.look.hot_pixel = IspLook::HotPixelMode::kFast;
    ASSERT_TRUE(isp.Apply(hp));
    EXPECT_EQ(state.payloads.count(HardwareIsp::kColorMatrix), 0u);
    EXPECT_EQ(state.payloads.count(HardwareIsp::kLensShading), 0u);

    // Scene look biases update WB, saturation, and gamma independently.
    state.payloads.clear();
    IspParams scene;
    scene.look.wb_scale = {1.25f, 0.75f};
    scene.look.saturation_scale = 1.2f;
    scene.look.contrast_delta = 0.1f;
    ASSERT_TRUE(isp.Apply(scene));
    EXPECT_EQ(Values<uint16_t>(state.payloads[HardwareIsp::kWhiteBalance]),
              (std::vector<uint16_t>{160, 128, 96}));
    EXPECT_GT(state.controls[V4L2_CID_SATURATION], 128);
    EXPECT_NE(state.payloads[HardwareIsp::kGamma], gamma);
    EXPECT_EQ(state.payloads.count(HardwareIsp::kColorMatrix), 0u);
    EXPECT_EQ(state.payloads.count(HardwareIsp::kLensShading), 0u);

    EXPECT_TRUE(HardwareIsp::Supports(params.look));
    params.look.curves[2] = {};
    EXPECT_FALSE(HardwareIsp::Supports(params.look));
}

TEST_F(HardwareIspTest, ShadowLift) {
    auto device = Openers().subdev(kPix);
    ASSERT_TRUE(device.ok());
    const IspTuning tuning;
    HardwareIsp isp(device->get(), tuning);
    IspParams params;
    ASSERT_TRUE(isp.Start(params));
    auto& state = graph_.SubDevice(kPix);
    const auto plain = Values<uint16_t>(state.payloads[HardwareIsp::kGamma]);
    state.payloads.clear();

    params.shadow_lift = 3.0;
    params.analogue_gain = 16.0;
    ASSERT_TRUE(isp.Apply(params));
    const auto lifted = Values<uint16_t>(state.payloads[HardwareIsp::kGamma]);
    ASSERT_EQ(lifted.size(), plain.size());
    EXPECT_GT(lifted[8], plain[8] * 3 / 2);
    EXPECT_EQ(lifted.back(), plain.back());
    EXPECT_TRUE(std::is_sorted(lifted.begin(), lifted.end()));
    // Nothing else changes.
    EXPECT_EQ(state.payloads.count(HardwareIsp::kLensShading), 0u);
    EXPECT_EQ(state.payloads.count(HardwareIsp::kColorMatrix), 0u);
}

TEST_F(HardwareIspTest, CorrectShadows) {
    IspTuning tuning;
    tuning.black_level = 64;
    auto device = Openers().subdev(kPix);
    ASSERT_TRUE(device.ok());
    HardwareIsp isp(device->get(), tuning);
    ASSERT_TRUE(isp.Start(IspParams{}));

    LowBitStats stats;
    stats.columns = 2;
    stats.rows = 2;
    stats.row_height = 32;
    stats.sample.assign(4, {71.0f, 71.0f, 71.0f});
    stats.low_bits.assign(4, {1.5f, 1.5f, 1.5f});
    I420Image image;
    // More than one vector wide, with a rest.
    constexpr int kColumns = 21;
    image.Resize(2 * kColumns, 4);
    const auto fill = [&](int luma) {
        std::fill_n(image.y(), 2 * kColumns * 4, static_cast<uint8_t>(luma));
        std::fill_n(image.u(), kColumns * 2, 120);
        std::fill_n(image.v(), kColumns * 2, 130);
    };
    // As the driver assumes.
    fill(30);
    isp.CorrectShadows(stats, &image);
    EXPECT_EQ(image.u()[0], 120);
    EXPECT_EQ(image.v()[0], 130);

    // The ISP saw too little blue.
    stats.low_bits.assign(4, {1.5f, 1.5f, 3.0f});
    ASSERT_TRUE(isp.Start(IspParams{}));
    isp.CorrectShadows(stats, &image);
    EXPECT_EQ(image.u()[0], 122);
    EXPECT_LE(image.v()[0], 130);
    for (int i = 0; i < 2 * kColumns; ++i) {
        EXPECT_EQ(image.u()[i], image.u()[0]) << i;
        EXPECT_EQ(image.v()[i], image.v()[0]) << i;
    }

    // The same again for a frame that was not measured.
    const uint8_t blue = image.u()[0];
    fill(30);
    isp.CorrectShadows({.columns = 2, .rows = 2, .row_height = 32}, &image, /*measured=*/false);
    EXPECT_EQ(image.u()[0], blue);

    // Bright pixels stay as they are.
    fill(128);
    isp.CorrectShadows(stats, &image);
    EXPECT_EQ(image.u()[0], 120);
    EXPECT_EQ(image.v()[0], 130);
}

TEST_F(HardwareIspTest, Captures) {
    auto stream = Stream();
    ASSERT_TRUE(stream->Prepare(Settings()).ok());
    I420Image image;
    ASSERT_TRUE(stream->Capture(&image).ok());
    EXPECT_EQ(image.size(), (Size{32, 24}));
    EXPECT_EQ(image.y()[0], 77);
    EXPECT_TRUE(stream->exposure().valid);

    // Still captures come from the software ISP.
    ASSERT_TRUE(stream->Prepare(Settings(), /*still=*/true).ok());
    ASSERT_TRUE(stream->Capture(&image).ok());
    EXPECT_NE(image.y()[0], 77);
    stream->Stop();
}

TEST_F(HardwareIspTest, StillBurst) {
    // Dark: AE without a sensor to control uses digital gain.
    std::vector<uint8_t> dark(kWidth * kHeight * 2);
    for (size_t i = 0; i < dark.size(); i += 2) dark[i] = 80;
    raw_->frames = {dark};
    auto stream = Stream();
    I420Image image;
    RequestSettings settings = Settings();
    settings.ae_mode = ANDROID_CONTROL_AE_MODE_ON;
    for (int i = 0; i < 30; ++i) {
        ASSERT_TRUE(stream->Prepare(settings).ok());
        ASSERT_TRUE(stream->Capture(&image).ok());
    }
    const auto frames_of = [&](RawImage* raw = nullptr) {
        // Waits for the frame that is captured in the background.
        EXPECT_TRUE(stream->Prepare(settings, /*still=*/true, raw != nullptr).ok());
        const int before = raw_->dequeued;
        EXPECT_TRUE(stream->Capture(&image, {}, raw).ok());
        EXPECT_EQ(image.size(), (Size{kWidth, kHeight}));
        return raw_->dequeued - before;
    };
    EXPECT_EQ(frames_of(), 1);
    settings.still_capture = true;
    EXPECT_EQ(frames_of(), 4);

    RawImage raw;
    EXPECT_EQ(frames_of(&raw), 1);
    EXPECT_EQ(raw.samples[0], 80);
    settings.look.curves.fill({0.0f, 0.0f, 1.0f, 1.0f});
    EXPECT_EQ(frames_of(), 1);
    settings.look = {};
    settings.ae_mode = ANDROID_CONTROL_AE_MODE_OFF;
    settings.post_raw_sensitivity_boost = 400;
    EXPECT_EQ(frames_of(), 1);
    stream->Stop();
}

TEST_F(HardwareIspTest, CurvePerColour) {
    auto stream = Stream();
    I420Image image;
    RequestSettings settings = Settings();
    settings.look.curves = {std::vector<float>{0.0f, 0.0f, 1.0f, 1.0f},
                            {0.0f, 0.0f, 1.0f, 0.5f},
                            {0.0f, 0.0f, 1.0f, 0.2f}};
    ASSERT_TRUE(stream->Prepare(settings).ok());
    ASSERT_TRUE(stream->Capture(&image).ok());
    EXPECT_NE(image.y()[0], 77);
    EXPECT_EQ(stream->exposure().look, settings.look);

    ASSERT_TRUE(stream->Prepare(Settings()).ok());
    ASSERT_TRUE(stream->Capture(&image).ok());
    EXPECT_EQ(image.y()[0], 77);
    stream->Stop();
}

TEST_F(HardwareIspTest, StartsAgain) {
    // A sensor that does not answer once.
    image_->start_errors = {ETIMEDOUT};
    auto stream = Stream();
    I420Image image;
    ASSERT_TRUE(stream->Prepare(Settings()).ok());
    ASSERT_TRUE(stream->Capture(&image).ok());
    EXPECT_EQ(image.y()[0], 77);
    stream->Stop();

    // And one that never does while the ISP is in use.
    image_->start_errors = {ETIMEDOUT, ETIMEDOUT};
    ASSERT_TRUE(stream->Prepare(Settings()).ok());
    ASSERT_TRUE(stream->Capture(&image).ok());
    EXPECT_NE(image.y()[0], 77);
    stream->Stop();
}

TEST_F(HardwareIspTest, ResyncsWhenAhead) {
    // Hardware ISP starts one frame ahead of raw (ts 1.033s vs 1.000s).
    // Capture() prefetches one frame in the background whose synthetic 1 s
    // timestamp is older than CLOCK_MONOTONIC, so every other raw sequence is
    // discarded while the ISP stays locked onto the matching sequence.
    image_->frames = {std::vector<uint8_t>(32 * 24 * 3 / 2, 77),
                      std::vector<uint8_t>(32 * 24 * 3 / 2, 88),
                      std::vector<uint8_t>(32 * 24 * 3 / 2, 99)};
    image_->dequeued = 1;
    auto stream = Stream();
    I420Image image;
    ASSERT_TRUE(stream->Prepare(Settings()).ok());
    ASSERT_TRUE(stream->Capture(&image).ok());
    EXPECT_NE(image.y()[0], 77);
    ASSERT_TRUE(stream->Capture(&image).ok());
    EXPECT_EQ(image.y()[0], 88);
    ASSERT_TRUE(stream->Capture(&image).ok());
    EXPECT_EQ(image.y()[0], 99);
    stream->Stop();
    EXPECT_EQ(image_->dequeued, raw_->dequeued);
    EXPECT_TRUE(LinkEnabled(csid_ispif1_));
}

TEST_F(HardwareIspTest, PrepAndStreamOrder) {
    std::vector<std::string> events;
    raw_->events = &events;
    image_->events = &events;
    auto stream = Stream();
    ASSERT_TRUE(stream->Prepare(Settings()).ok());
    stream->Stop();
    EXPECT_EQ(events, (std::vector<std::string>{"/dev/video3:prepare", "/dev/video0:prepare",
                                                 "/dev/video3:streamon", "/dev/video0:streamon"}));
    EXPECT_GE(image_->backlog, 6u);
    EXPECT_EQ(raw_->backlog, 0u);
}

TEST_F(HardwareIspTest, FitsShortNv12Buffer) {
    auto& sensor = graph_.SubDevice("/dev/v4l-subdev10");
    sensor.sizes[{0, MEDIA_BUS_FMT_SRGGB10_1X10}] = {{3672, 2760, {{1, 30}}}};
    auto controller = PipelineController::Open(Discover(), Openers());
    ASSERT_TRUE(controller.ok());
    ASSERT_TRUE((*controller)->Configure(V4L2_PIX_FMT_SRGGB10, {3672, 2760}).ok());

    image_->max_nv12_rows = 4096;
    auto size = (*controller)->ConfigureIsp({3664, 2760});
    ASSERT_TRUE(size.ok()) << size.error().message();
    EXPECT_EQ(*size, (Size{3616, 2728}));
    EXPECT_EQ(image_->format->planes[0].size_image, 3616u * 2728u * 3u / 2u);

    image_->max_nv12_rows = 1;
    EXPECT_FALSE((*controller)->ConfigureIsp({3664, 2760}).ok());
}

TEST_F(HardwareIspTest, FallsBack) {
    image_->dequeue_error = ETIMEDOUT;
    auto stream = Stream();
    I420Image image;
    for (int i = 0; i < 5; ++i) {
        ASSERT_TRUE(stream->Prepare(Settings()).ok());
        ASSERT_TRUE(stream->Capture(&image).ok());
        EXPECT_EQ(image.size(), (Size{32, 24}));
        EXPECT_NE(image.y()[0], 77);
    }
    stream->Stop();
    EXPECT_FALSE(LinkEnabled(csid_ispif1_));
}

}  // namespace
}  // namespace aidl::android::hardware::camera::mainline
