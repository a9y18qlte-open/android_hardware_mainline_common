/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#include <linux/videodev2.h>

#include <gtest/gtest.h>

#include "device/StreamPlanner.h"

namespace aidl::android::hardware::camera::mainline {
namespace {

FrameSize Frame(uint32_t width, uint32_t height, std::vector<Fraction> intervals) {
    return {width, height, std::move(intervals)};
}

FormatDescription Format(uint32_t fourcc, std::vector<FrameSize> sizes, bool emulated = false) {
    FormatDescription format;
    format.fourcc = fourcc;
    format.sizes = std::move(sizes);
    format.emulated = emulated;
    return format;
}

// A typical USB 2.0 webcam: YUYV is slow at high resolutions, MJPEG is not.
std::vector<FormatDescription> Webcam() {
    return {
            Format(V4L2_PIX_FMT_YUYV, {Frame(1920, 1080, {{1, 5}}), Frame(1280, 720, {{1, 10}}),
                                       Frame(640, 480, {{1, 30}, {1, 15}})}),
            Format(V4L2_PIX_FMT_MJPEG, {Frame(1920, 1080, {{1, 30}}), Frame(1280, 720, {{1, 30}}),
                                        Frame(640, 480, {{1, 30}})}),
    };
}

TEST(StreamPlannerTest, OutputSizesIncludeStandardSizes) {
    StreamPlanner planner(Webcam());
    EXPECT_EQ(planner.MaxSize(), (Size{1920, 1080}));
    EXPECT_TRUE(planner.IsOutputSize({1920, 1080}));
    EXPECT_TRUE(planner.IsOutputSize({640, 480}));
    // Standard sizes that fit.
    EXPECT_TRUE(planner.IsOutputSize({320, 240}));
    EXPECT_TRUE(planner.IsOutputSize({176, 144}));
    EXPECT_TRUE(planner.IsOutputSize({1440, 1080}));
    EXPECT_TRUE(planner.IsOutputSize({1280, 960}));
    EXPECT_FALSE(planner.IsOutputSize({2560, 1440}));
    EXPECT_FALSE(planner.IsOutputSize({100, 100}));

    // Largest first, no duplicates.
    const auto& sizes = planner.OutputSizes();
    ASSERT_FALSE(sizes.empty());
    EXPECT_EQ(sizes.front().size, (Size{1920, 1080}));
    for (size_t i = 1; i < sizes.size(); ++i) {
        EXPECT_GE(sizes[i - 1].size.Area(), sizes[i].size.Area());
        EXPECT_NE(sizes[i - 1].size, sizes[i].size);
    }
}

TEST(StreamPlannerTest, OutputDurationIsFastestContainingMode) {
    StreamPlanner planner(Webcam());
    for (const auto& output : planner.OutputSizes()) {
        // MJPEG gives 30 fps everywhere.
        EXPECT_EQ(output.min_frame_duration_ns, 33'333'333) << output.size.width;
    }
}

TEST(StreamPlannerTest, PlanPrefersFrameRateThenSize) {
    StreamPlanner planner(Webcam());

    // 640x480: YUYV at 30 fps, no need to decode MJPEG.
    auto mode = planner.Plan({{640, 480}});
    ASSERT_TRUE(mode.has_value());
    EXPECT_EQ(mode->fourcc, V4L2_PIX_FMT_YUYV);
    EXPECT_EQ(mode->size, (Size{640, 480}));

    // 1280x720: YUYV only does 10 fps, MJPEG 30.
    mode = planner.Plan({{1280, 720}, {320, 240}});
    ASSERT_TRUE(mode.has_value());
    EXPECT_EQ(mode->fourcc, V4L2_PIX_FMT_MJPEG);
    EXPECT_EQ(mode->size, (Size{1280, 720}));

    // A 4:3 and a 16:9 output need a mode containing both.
    mode = planner.Plan({{1280, 720}, {640, 480}});
    ASSERT_TRUE(mode.has_value());
    EXPECT_EQ(mode->size, (Size{1280, 720}));
}

TEST(StreamPlannerTest, PlanFailsWhenNothingFits) {
    StreamPlanner planner(Webcam());
    EXPECT_FALSE(planner.Plan({{2560, 1440}}).has_value());
    EXPECT_FALSE(planner.Plan({{1920, 1080}, {640, 1200}}).has_value());
}

TEST(StreamPlannerTest, PlanAvoidsEmulatedFormats) {
    StreamPlanner planner({
            Format(V4L2_PIX_FMT_RGB24, {Frame(640, 480, {{1, 30}})}, /*emulated=*/true),
            Format(V4L2_PIX_FMT_NV12, {Frame(640, 480, {{1, 30}})}),
    });
    auto mode = planner.Plan({{640, 480}});
    ASSERT_TRUE(mode.has_value());
    EXPECT_EQ(mode->fourcc, V4L2_PIX_FMT_NV12);
}

TEST(StreamPlannerTest, IgnoresUnusableFormats) {
    StreamPlanner planner({
            Format(V4L2_PIX_FMT_H264, {Frame(2592, 1944, {{1, 30}})}),
            Format(V4L2_PIX_FMT_YUYV,
                   {Frame(640, 480, {}), Frame(0, 0, {{1, 30}}), Frame(320, 240, {{1, 30}})}),
    });
    EXPECT_EQ(planner.MaxSize(), (Size{320, 240}));
    EXPECT_EQ(planner.Modes().size(), 1u);
}

TEST(StreamPlannerTest, FrameRates) {
    StreamPlanner planner(Webcam());
    EXPECT_EQ(planner.FrameRates(), (std::vector<int32_t>{5, 10, 15, 30}));

    StreamPlanner ntsc({Format(V4L2_PIX_FMT_YUYV, {
                                                          Frame(720, 480, {{1001, 30000}}),
                                                  })});
    EXPECT_EQ(ntsc.FrameRates(), (std::vector<int32_t>{30}));
}

TEST(StreamPlannerTest, AddsExactFourThreeSizeForHighResSensor) {
    StreamPlanner tele({Format(V4L2_PIX_FMT_SGRBG10P, {Frame(3672, 2760, {{1, 30}})})});
    EXPECT_EQ(tele.MaxSize(), (Size{3672, 2760}));
    EXPECT_TRUE(tele.IsOutputSize({3648, 2736}));

    StreamPlanner exact({Format(V4L2_PIX_FMT_SGRBG10P, {Frame(3264, 2448, {{1, 30}})})});
    EXPECT_EQ(exact.MaxSize(), (Size{3264, 2448}));
    const int64_t max_area = Size{3264, 2448}.Area();
    const int64_t qhd_area = Size{2560, 1440}.Area();
    for (const auto& output : exact.OutputSizes()) {
        EXPECT_FALSE(output.size.Area() < max_area && output.size.Area() > qhd_area)
                << output.size.width << "x" << output.size.height;
    }
}

// A phone sensor: slow modes with the full field of view, a 16:9 one at 60 fps
// and slow motion modes.
std::vector<FormatDescription> PhoneSensor() {
    auto cropped = [](FrameSize size, FieldOfView field) {
        size.field = field;
        return size;
    };
    return {Format(V4L2_PIX_FMT_SRGGB10P,
                   {Frame(5760, 4312, {{1, 30}}),
                    cropped(Frame(2880, 2154, {{1, 30}}), {0, 0, 1, 0.999}),
                    cropped(Frame(2880, 1620, {{1, 60}}), {0.003, 0.12, 0.997, 0.7514}),
                    cropped(Frame(1920, 1080, {{1, 120}}), {0.17, 0.25, 0.667, 0.5}),
                    cropped(Frame(1280, 720, {{1, 240}}), {0.28, 0.33, 0.444, 0.334})})};
}

TEST(StreamPlannerTest, FastModeOnlyWhenAsked) {
    StreamPlanner planner(PhoneSensor());
    auto mode = planner.Plan({{1920, 1080}});
    ASSERT_TRUE(mode.has_value());
    EXPECT_EQ(mode->size, (Size{2880, 2154}));

    for (const Size size : {Size{1280, 720}, Size{1920, 1080}, Size{2560, 1440}}) {
        mode = planner.Plan({size}, 60);
        ASSERT_TRUE(mode.has_value());
        EXPECT_EQ(mode->size, (Size{2880, 1620}));
        EXPECT_DOUBLE_EQ(mode->field.height, 0.7514);
    }
    // Too large for that mode.
    mode = planner.Plan({{2880, 2154}}, 60);
    ASSERT_TRUE(mode.has_value());
    EXPECT_EQ(mode->size, (Size{2880, 2154}));
}

TEST(StreamPlannerTest, HighSpeed) {
    StreamPlanner planner(PhoneSensor());
    EXPECT_EQ(planner.HighSpeedOutputs(),
              (std::vector<HighSpeedOutput>{
                      {{1920, 1080}, 120}, {{1280, 720}, 120}, {{1280, 720}, 240}}));
    auto mode = planner.PlanHighSpeed({{1280, 720}, 240});
    ASSERT_TRUE(mode.has_value());
    EXPECT_EQ(mode->size, (Size{1280, 720}));
    // Shows more of the scene.
    mode = planner.PlanHighSpeed({{1280, 720}, 120});
    ASSERT_TRUE(mode.has_value());
    EXPECT_EQ(mode->size, (Size{1920, 1080}));
    EXPECT_FALSE(planner.PlanHighSpeed({{1920, 1080}, 240}).has_value());

    // Smaller than what slow motion video needs.
    StreamPlanner small({Format(V4L2_PIX_FMT_SRGGB10P, {Frame(3264, 2448, {{1, 30}}),
                                                        Frame(800, 600, {{1, 120}})})});
    EXPECT_TRUE(small.HighSpeedOutputs().empty());
    EXPECT_TRUE(StreamPlanner(Webcam()).HighSpeedOutputs().empty());
}

TEST(StreamPlannerTest, SlowMotionModesAreNotOffered) {
    StreamPlanner planner(PhoneSensor());
    EXPECT_EQ(planner.FrameRates(), (std::vector<int32_t>{30, 60}));
    EXPECT_TRUE(planner.HasFullField(30));
    EXPECT_FALSE(planner.HasFullField(60));
    for (const auto& output : planner.OutputSizes()) {
        const bool fast = Size{2880, 1620}.Contains(output.size);
        EXPECT_EQ(output.min_frame_duration_ns, fast ? 16'666'666 : 33'333'333)
                << output.size.width << "x" << output.size.height;
    }
    EXPECT_TRUE(planner.IsOutputSize({2560, 1440}));

    // Other formats need no processing on the way.
    StreamPlanner webcam({Format(V4L2_PIX_FMT_MJPEG, {Frame(1280, 720, {{1, 120}})})});
    EXPECT_EQ(webcam.FrameRates(), (std::vector<int32_t>{120}));
}

TEST(StreamPlannerTest, Empty) {
    StreamPlanner planner({});
    EXPECT_TRUE(planner.OutputSizes().empty());
    EXPECT_FALSE(planner.Plan({{640, 480}}).has_value());
    EXPECT_TRUE(planner.FrameRates().empty());
}

TEST(StreamPlannerTest, Upscaled4k) {
    // Disabled without a hardware-ISP upscale limit.
    EXPECT_FALSE(StreamPlanner(PhoneSensor()).IsOutputSize({3840, 2160}));

    StreamPlanner planner(PhoneSensor(), /*max_upscale_source_width=*/4096);
    EXPECT_TRUE(planner.IsOutputSize({3840, 2160}));
    EXPECT_TRUE(planner.IsUpscaledSize({3840, 2160}));
    EXPECT_TRUE(planner.NeedsUpscale({{3840, 2160}, {1920, 1080}}));
    EXPECT_FALSE(planner.NeedsUpscale({{2560, 1440}}));

    // Offered at 30 fps, not 60 fps.
    const auto& sizes = planner.OutputSizes();
    const auto uhd = std::find_if(sizes.begin(), sizes.end(),
                                  [](const OutputSize& o) { return o.size == Size{3840, 2160}; });
    ASSERT_NE(uhd, sizes.end());
    EXPECT_EQ(uhd->min_frame_duration_ns, 33'333'333);

    // Preview routes through the binned full-field hardware ISP mode even when 60 fps is asked.
    auto preview = planner.PlanPreview({{3840, 2160}, {1920, 1080}});
    ASSERT_TRUE(preview.has_value());
    EXPECT_EQ(preview->size, (Size{2880, 2154}));
    auto preview_fast = planner.PlanPreview({{3840, 2160}}, 60);
    ASSERT_TRUE(preview_fast.has_value());
    EXPECT_EQ(preview_fast->size, (Size{2880, 2154}));

    // Native Plan() still selects the full sensor mode for stills.
    auto native = planner.Plan({{3840, 2160}});
    ASSERT_TRUE(native.has_value());
    EXPECT_EQ(native->size, (Size{5760, 4312}));

    // Falls back to the 60 fps binned mode when it is the only >=2560x1440 ISP mode,
    // still capped at 30 fps.
    StreamPlanner only_fast({Format(V4L2_PIX_FMT_SRGGB10P,
                                    {Frame(5760, 4312, {{1, 30}}),
                                     Frame(2880, 1620, {{1, 60}})})},
                            4096);
    ASSERT_TRUE(only_fast.IsUpscaledSize({3840, 2160}));
    const auto fast_uhd = std::find_if(
            only_fast.OutputSizes().begin(), only_fast.OutputSizes().end(),
            [](const OutputSize& o) { return o.size == Size{3840, 2160}; });
    ASSERT_NE(fast_uhd, only_fast.OutputSizes().end());
    EXPECT_EQ(fast_uhd->min_frame_duration_ns, 33'333'333);
    auto fast_preview = only_fast.PlanPreview({{3840, 2160}}, 60);
    ASSERT_TRUE(fast_preview.has_value());
    EXPECT_EQ(fast_preview->size, (Size{2880, 1620}));

    // Does not invent a faster rate than the source mode supports.
    StreamPlanner slow({Format(V4L2_PIX_FMT_SRGGB10P,
                               {Frame(5760, 4312, {{1, 24}}),
                                Frame(2880, 2154, {{1, 24}})})},
                       4096);
    const auto slow_uhd = std::find_if(
            slow.OutputSizes().begin(), slow.OutputSizes().end(),
            [](const OutputSize& o) { return o.size == Size{3840, 2160}; });
    ASSERT_NE(slow_uhd, slow.OutputSizes().end());
    EXPECT_EQ(slow_uhd->min_frame_duration_ns, 41'666'666);

    // Rejected when sensor is smaller than 4K, when no >=2560x1440 ISP mode exists,
    // or when a hardware-ISP-sized mode already contains 4K.
    StreamPlanner small({Format(V4L2_PIX_FMT_SRGGB10P,
                                {Frame(3672, 2760, {{1, 30}}), Frame(2880, 2154, {{1, 30}})})},
                        4096);
    EXPECT_FALSE(small.IsOutputSize({3840, 2160}));

    StreamPlanner no_source({Format(V4L2_PIX_FMT_SRGGB10P,
                                    {Frame(5760, 4312, {{1, 30}}), Frame(1920, 1080, {{1, 30}})})},
                            4096);
    EXPECT_FALSE(no_source.IsOutputSize({3840, 2160}));

    StreamPlanner native_4k({Format(V4L2_PIX_FMT_SRGGB10P,
                                    {Frame(4096, 3072, {{1, 30}}), Frame(2880, 2154, {{1, 30}})})},
                            4096);
    EXPECT_FALSE(native_4k.IsUpscaledSize({3840, 2160}));
}

}  // namespace
}  // namespace aidl::android::hardware::camera::mainline
