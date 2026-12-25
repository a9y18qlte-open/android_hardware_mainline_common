/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#include <linux/videodev2.h>

#include <algorithm>
#include <cmath>
#include <functional>
#include <random>

#include <gtest/gtest.h>

#include "isp/FrameMerger.h"
#include "isp/SoftIsp.h"
#include "isp/ToneMap.h"

namespace aidl::android::hardware::camera::mainline {
namespace {

constexpr int kBlack = 64;
constexpr int kWhite = 1023;
constexpr NoiseModel kNoise = {.shot = 1.7e-4, .read = 1e-7};

CaptureFormat Format(int width, int height) {
    CaptureFormat format;
    format.fourcc = V4L2_PIX_FMT_SRGGB10;
    format.width = width;
    format.height = height;
    format.planes = {{static_cast<uint32_t>(width * 2), static_cast<uint32_t>(width * height * 2)}};
    return format;
}

// A gray scene, with the noise of the model at that gain (none at 0).
RawImage Scene(int width, int height, const std::function<double(int, int)>& level, double gain,
               uint32_t seed) {
    RawImage raw;
    raw.size = {width, height};
    raw.samples.resize(static_cast<size_t>(width) * height);
    std::mt19937 random(seed);
    std::normal_distribution<double> normal;
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            const double linear = level(x, y);
            const double sigma =
                    std::sqrt(kNoise.shot * gain * linear + kNoise.read * gain * gain);
            const double value = kBlack + (linear + sigma * normal(random)) * (kWhite - kBlack);
            raw.samples[static_cast<size_t>(y) * width + x] =
                    static_cast<uint16_t>(std::clamp(std::lround(value), 0L, 1023L));
        }
    }
    return raw;
}

struct Spread {
    double mean;
    double deviation;
};

template <typename T>
Spread Measure(const T* data, int stride, const Rect& window) {
    double sum = 0.0, squares = 0.0;
    for (int y = window.y; y < window.y + window.height; ++y) {
        for (int x = window.x; x < window.x + window.width; ++x) {
            const double value = data[static_cast<size_t>(y) * stride + x];
            sum += value;
            squares += value * value;
        }
    }
    const double count = static_cast<double>(window.width) * window.height;
    return {sum / count, std::sqrt(std::max(squares / count - sum * sum / count / count, 0.0))};
}

IspTuning Tuning() {
    IspTuning tuning;
    tuning.black_level = kBlack;
    tuning.noise = kNoise;
    tuning.luma_denoise = 3.0f;
    return tuning;
}

TEST(LocalToneMapTest, FollowsAreas) {
    // Dark left half with stripes, bright right half.
    constexpr int kColumns = 64;
    constexpr int kRows = 48;
    std::vector<float> luminance;
    for (int i = 0; i < kColumns * kRows; ++i) {
        luminance.push_back(i % kColumns < kColumns / 2 ? 0.02f : 0.8f);
    }
    LocalToneMap map;
    map.Build(luminance, kColumns, kRows, 4.0);
    ASSERT_TRUE(map.active());
    std::vector<int32_t> weights(kColumns), offsets(kColumns);
    map.RowCoefficients(kRows / 2, 0.0, 1.0, kColumns, weights.data(), offsets.data());
    std::vector<int16_t> pixels(kColumns);
    std::vector<uint16_t> gains(kColumns);
    const auto gain_of = [&](double level, int x) {
        std::fill(pixels.begin(), pixels.end(), static_cast<int16_t>(level * 16383));
        map.RowGains(pixels.data(), pixels.data(), weights.data(), offsets.data(), kColumns,
                     gains.data());
        return gains[x] / static_cast<double>(1 << LocalToneMap::kGainShift);
    };
    EXPECT_NEAR(gain_of(0.02, 4), LiftGain(0.02, 4.0), 0.15);
    EXPECT_NEAR(gain_of(0.8, kColumns - 5), LiftGain(0.8, 4.0), 0.1);
    // Contrast within the dark area does not shrink.
    EXPECT_GE(0.04 * gain_of(0.04, 4), 2.0 * 0.02 * gain_of(0.02, 4));

    map.Build(luminance, kColumns, kRows, 1.0);
    EXPECT_FALSE(map.active());
}

class StillIspTest : public ::testing::Test {
  protected:
    static constexpr int kWidth = 512;
    static constexpr int kHeight = 384;

    CapturedFrame Frame(const RawImage& raw) {
        CapturedFrame frame;
        frame.planes = {{reinterpret_cast<const uint8_t*>(raw.samples.data()),
                         raw.samples.size() * 2}};
        return frame;
    }

    const CaptureFormat format_ = Format(kWidth, kHeight);
    SoftIsp isp_{Tuning()};
};

TEST_F(StillIspTest, SameBrightnessLessNoise) {
    IspParams params;
    params.analogue_gain = 8.0;
    const RawImage raw = Scene(
            kWidth, kHeight, [](int x, int) { return x < kWidth / 2 ? 0.05 : 0.4; }, 8.0, 1);
    I420Image fast, still;
    ASSERT_TRUE(isp_.Process(format_, Frame(raw), params, &fast));
    ASSERT_TRUE(isp_.ProcessStill(format_, raw, params, &still));
    ASSERT_EQ(still.size(), fast.size());
    for (const int x : {32, kWidth / 2 + 32}) {
        const Rect window = {x, 32, 192, 256};
        const Spread before = Measure(fast.y(), fast.y_stride(), window);
        const Spread after = Measure(still.y(), still.y_stride(), window);
        EXPECT_NEAR(after.mean, before.mean, 2.0);
        EXPECT_LT(after.deviation, before.deviation * 0.7);
        const Rect chroma = {x / 2, 16, 96, 128};
        EXPECT_NEAR(Measure(still.u(), still.uv_stride(), chroma).mean, 128, 1.0);
        EXPECT_NEAR(Measure(still.v(), still.uv_stride(), chroma).mean, 128, 1.0);
        EXPECT_LT(Measure(still.u(), still.uv_stride(), chroma).deviation, 1.5);
    }
    // The edge stays where it is, and as sharp.
    const Rect left = {kWidth / 2 - 6, 32, 2, 256};
    const Rect right = {kWidth / 2 + 4, 32, 2, 256};
    EXPECT_GT(Measure(still.y(), still.y_stride(), right).mean -
                      Measure(still.y(), still.y_stride(), left).mean,
              0.9 * (Measure(fast.y(), fast.y_stride(), {400, 32, 64, 256}).mean -
                     Measure(fast.y(), fast.y_stride(), {64, 32, 64, 256}).mean));

    params.look.denoise = false;
    ASSERT_TRUE(isp_.ProcessStill(format_, raw, params, &fast));
    EXPECT_GT(Measure(fast.y(), fast.y_stride(), {32, 32, 192, 256}).deviation,
              1.5 * Measure(still.y(), still.y_stride(), {32, 32, 192, 256}).deviation);
}

TEST_F(StillIspTest, LiftsShadows) {
    const RawImage raw = Scene(
            kWidth, kHeight, [](int x, int) { return x < kWidth / 2 ? 0.01 : 0.8; }, 0.0, 1);
    I420Image plain, lifted;
    IspParams params;
    ASSERT_TRUE(isp_.ProcessStill(format_, raw, params, &plain));
    params.shadow_lift = 4.0;
    ASSERT_TRUE(isp_.ProcessStill(format_, raw, params, &lifted));
    const Rect dark = {32, 32, 128, 256};
    const Rect bright = {352, 32, 128, 256};
    EXPECT_GT(Measure(lifted.y(), lifted.y_stride(), dark).mean,
              Measure(plain.y(), plain.y_stride(), dark).mean + 15);
    EXPECT_NEAR(Measure(lifted.y(), lifted.y_stride(), bright).mean,
                Measure(plain.y(), plain.y_stride(), bright).mean, 12);

    // Not with a curve of the app.
    params.look.curves.fill({0.0f, 0.0f, 1.0f, 1.0f});
    ASSERT_TRUE(isp_.ProcessStill(format_, raw, params, &lifted));
    EXPECT_NEAR(Measure(lifted.y(), lifted.y_stride(), dark).mean, 16 + 0.01 * 219, 1.0);
}

TEST_F(StillIspTest, Window) {
    const RawImage raw = Scene(
            kWidth, kHeight, [](int x, int y) { return 0.1 + 0.3 * x / kWidth + 0.2 * y / kHeight; },
            0.0, 1);
    I420Image whole, part;
    ASSERT_TRUE(isp_.ProcessStill(format_, raw, {}, &whole));
    ASSERT_TRUE(isp_.ProcessStill(format_, raw, {}, &part, Rect{128, 96, 256, 192}));
    ASSERT_EQ(part.size(), (Size{256, 192}));
    for (const int y : {20, 100, 180}) {
        for (const int x : {20, 130, 240}) {
            EXPECT_NEAR(part.y()[y * part.y_stride() + x],
                        whole.y()[(y + 96) * whole.y_stride() + x + 128], 1);
        }
    }
    RawImage small;
    small.size = {8, 8};
    small.samples.resize(64);
    EXPECT_FALSE(isp_.ProcessStill(Format(8, 8), small, {}, &part));
}

TEST_F(StillIspTest, RemovesHotPixel) {
    RawImage clean = Scene(kWidth, kHeight, [](int, int) { return 0.1; }, 0.0, 1);
    RawImage hot = clean;
    hot.samples[100 * kWidth + 120] = kWhite;
    IspParams params;
    params.look.denoise = false;
    I420Image ref, off, hq;
    ASSERT_TRUE(isp_.ProcessStill(format_, clean, params, &ref));
    ASSERT_TRUE(isp_.ProcessStill(format_, hot, params, &off));
    params.look.hot_pixel = IspLook::HotPixelMode::kHighQuality;
    ASSERT_TRUE(isp_.ProcessStill(format_, hot, params, &hq));
    EXPECT_GT(off.y()[100 * off.y_stride() + 120], ref.y()[100 * ref.y_stride() + 120] + 40);
    EXPECT_NEAR(hq.y()[100 * hq.y_stride() + 120], ref.y()[100 * ref.y_stride() + 120], 1);
    params.look.denoise = true;
    ASSERT_TRUE(isp_.ProcessStill(format_, clean, params, &ref));
    ASSERT_TRUE(isp_.ProcessStill(format_, hot, params, &hq));
    EXPECT_NEAR(hq.y()[100 * hq.y_stride() + 120], ref.y()[100 * ref.y_stride() + 120], 1);
}

class FrameMergerTest : public StillIspTest {
  protected:
    // Texture that alignment can follow.
    static double Texture(int x, int y) {
        return 0.12 + 0.05 * std::sin(x * 0.11) * std::cos(y * 0.07) +
               0.04 * std::sin((x + 2 * y) * 0.031);
    }
};

TEST_F(FrameMergerTest, AlignsAndAverages) {
    constexpr double kGain = 8.0;
    const RawImage clean = Scene(kWidth, kHeight, Texture, 0.0, 1);
    const auto error = [&](const RawImage& raw, double scale) {
        double sum = 0.0;
        int count = 0;
        for (int y = 64; y < kHeight - 64; ++y) {
            for (int x = 64; x < kWidth - 64; ++x, ++count) {
                const size_t i = static_cast<size_t>(y) * kWidth + x;
                sum += std::pow(raw.samples[i] / scale - clean.samples[i], 2);
            }
        }
        return std::sqrt(sum / count);
    };
    RawImage raw = Scene(kWidth, kHeight, Texture, kGain, 2);
    const double before = error(raw, 1.0);
    auto merger = isp_.StartMerger(format_, raw, kGain);
    ASSERT_NE(merger, nullptr);
    for (int i = 1; i < 4; ++i) {
        // The hand moves, by whole Bayer blocks here.
        merger->Add(Scene(
                kWidth, kHeight,
                [&](int x, int y) { return Texture(x + 6 * i, y - 4 * i); }, kGain, 2 + i));
    }
    merger->Finish(&raw);
    EXPECT_LT(error(raw, 1 << (FrameMerger::kBits - 10)), before * 0.6);
    const auto& counts = merger->frame_counts();
    ASSERT_EQ(counts.size(), static_cast<size_t>(merger->columns()) * merger->rows());
    EXPECT_GT(counts[merger->columns() * 3 + 4], 3.0f);
}

TEST_F(FrameMergerTest, NoGhosts) {
    constexpr double kGain = 4.0;
    // Something bright that passes by on a flat ground.
    const auto scene = [&](int position, uint32_t seed) {
        return Scene(
                kWidth, kHeight,
                [&](int x, int y) {
                    return x >= position && x < position + 60 && y > 100 && y < 260 ? 0.6 : 0.1;
                },
                kGain, seed);
    };
    RawImage raw = scene(80, 1);
    auto merger = isp_.StartMerger(format_, raw, kGain);
    ASSERT_NE(merger, nullptr);
    for (int i = 1; i < 4; ++i) merger->Add(scene(80 + 90 * i, 1 + i));
    merger->Finish(&raw);
    const double scale = (kWhite - kBlack) * (1 << (FrameMerger::kBits - 10));
    const double black = kBlack << (FrameMerger::kBits - 10);
    const auto level = [&](const Rect& window) {
        return (Measure(raw.samples.data(), kWidth, window).mean - black) / scale;
    };
    EXPECT_NEAR(level({88, 112, 40, 136}), 0.6, 0.01);
    for (int i = 1; i < 4; ++i) EXPECT_NEAR(level({88 + 90 * i, 112, 40, 136}), 0.1, 0.01);
}

TEST(StillIspFormatTest, NoMergerForTwelveBits) {
    SoftIsp isp;
    CaptureFormat format = Format(64, 48);
    format.fourcc = V4L2_PIX_FMT_SRGGB12;
    EXPECT_EQ(isp.StartMerger(format, Scene(64, 48, [](int, int) { return 0.1; }, 0.0, 1), 1.0),
              nullptr);
}

}  // namespace
}  // namespace aidl::android::hardware::camera::mainline
