/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#include <linux/videodev2.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>

#include <gtest/gtest.h>

#include "isp/Autofocus.h"
#include "isp/BayerFormat.h"
#include "isp/Isp3A.h"
#include "isp/IspTuning.h"
#include "isp/SoftIsp.h"
#include "tests/FakeVideoDevice.h"

namespace aidl::android::hardware::camera::mainline {
namespace {

TEST(BayerFormatTest, Formats) {
    auto grbg = GetBayerFormat(V4L2_PIX_FMT_SGRBG10P);
    ASSERT_TRUE(grbg.has_value());
    EXPECT_EQ(grbg->bits, 10);
    EXPECT_EQ(grbg->packing, BayerPacking::kMipi10);
    EXPECT_EQ(grbg->ColorAt(0, 0), BayerColor::kGreenRed);
    EXPECT_EQ(grbg->ColorAt(1, 0), BayerColor::kRed);
    EXPECT_EQ(grbg->ColorAt(0, 1), BayerColor::kBlue);
    EXPECT_EQ(grbg->ColorAt(3, 3), BayerColor::kGreenBlue);
    EXPECT_EQ(grbg->RowBytes(8), 10u);

    auto bggr = GetBayerFormat(V4L2_PIX_FMT_SBGGR8);
    ASSERT_TRUE(bggr.has_value());
    EXPECT_EQ(bggr->ColorAt(0, 0), BayerColor::kBlue);
    EXPECT_EQ(bggr->ColorAt(1, 1), BayerColor::kRed);

    EXPECT_FALSE(GetBayerFormat(V4L2_PIX_FMT_SGRBG10DPCM8).has_value());
    EXPECT_FALSE(GetBayerFormat(V4L2_PIX_FMT_YUYV).has_value());
}

TEST(BayerFormatTest, Unpack) {
    uint16_t out[4];

    // 0x3ff, 0x000, 0x155, 0x2aa
    const uint8_t mipi10[] = {0xff, 0x00, 0x55, 0xaa, 0b10'01'00'11};
    UnpackBayerRow(*GetBayerFormat(V4L2_PIX_FMT_SRGGB10P), mipi10, 4, out);
    EXPECT_EQ(out[0], 0x3ff);
    EXPECT_EQ(out[1], 0x000);
    EXPECT_EQ(out[2], 0x155);
    EXPECT_EQ(out[3], 0x2aa);

    // 0xabc, 0x123
    const uint8_t mipi12[] = {0xab, 0x12, 0x3c};
    UnpackBayerRow(*GetBayerFormat(V4L2_PIX_FMT_SRGGB12P), mipi12, 2, out);
    EXPECT_EQ(out[0], 0xabc);
    EXPECT_EQ(out[1], 0x123);

    // Little endian, upper bits ignored.
    const uint8_t le16[] = {0xff, 0xff, 0x01, 0x02};
    UnpackBayerRow(*GetBayerFormat(V4L2_PIX_FMT_SRGGB10), le16, 2, out);
    EXPECT_EQ(out[0], 0x3ff);
    EXPECT_EQ(out[1], 0x201);
}

// An 8 bit mosaic with one value per colour.
std::vector<uint8_t> Mosaic(const BayerFormat& format, int width, int height, uint8_t red,
                            uint8_t green, uint8_t blue) {
    std::vector<uint8_t> mosaic(static_cast<size_t>(width) * height);
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            const BayerColor color = format.ColorAt(x, y);
            mosaic[static_cast<size_t>(y) * width + x] = color == BayerColor::kRed    ? red
                                                         : color == BayerColor::kBlue ? blue
                                                                                      : green;
        }
    }
    return mosaic;
}

TEST(DemosaicTest, FlatColor) {
    for (const uint32_t fourcc :
         {V4L2_PIX_FMT_SBGGR8, V4L2_PIX_FMT_SGBRG8, V4L2_PIX_FMT_SGRBG8, V4L2_PIX_FMT_SRGGB8}) {
        const BayerFormat format = *GetBayerFormat(fourcc);
        constexpr int kWidth = 8;
        constexpr int kHeight = 6;
        const auto mosaic = Mosaic(format, kWidth, kHeight, 200, 100, 50);
        std::vector<uint8_t> argb(kWidth * kHeight * 4);
        DemosaicBilinear(mosaic.data(), kWidth, kHeight, format, argb.data());
        // Every pixel, borders included.
        for (int i = 0; i < kWidth * kHeight; ++i) {
            EXPECT_EQ(argb[4 * i], 50) << "pixel " << i;
            EXPECT_EQ(argb[4 * i + 1], 100) << "pixel " << i;
            EXPECT_EQ(argb[4 * i + 2], 200) << "pixel " << i;
            EXPECT_EQ(argb[4 * i + 3], 255) << "pixel " << i;
        }
    }
}

class SoftIspTest : public ::testing::Test {
  protected:
    // An 8 bit GRBG frame with one value per colour.
    void Run(uint8_t red, uint8_t green, uint8_t blue, const IspParams& params = {}) {
        const BayerFormat bayer = *GetBayerFormat(V4L2_PIX_FMT_SGRBG8);
        data_ = Mosaic(bayer, kWidth, kHeight, red, green, blue);
        CaptureFormat format;
        format.fourcc = V4L2_PIX_FMT_SGRBG8;
        format.width = kWidth;
        format.height = kHeight;
        format.planes = {{kWidth, kWidth * kHeight}};
        CapturedFrame frame;
        frame.planes = {{data_.data(), data_.size()}};
        ASSERT_TRUE(isp_.Process(format, frame, params, &image_));
    }

    static constexpr int kWidth = 64;
    static constexpr int kHeight = 48;
    SoftIsp isp_;
    std::vector<uint8_t> data_;
    I420Image image_;
};

TEST_F(SoftIspTest, Gray) {
    Run(128, 128, 128);
    const IspStats& stats = isp_.stats();
    ASSERT_TRUE(stats.valid);
    // (128 - 16) / (255 - 16)
    EXPECT_NEAR(stats.red, 0.4686, 0.001);
    EXPECT_NEAR(stats.green, 0.4686, 0.001);
    EXPECT_NEAR(stats.blue, 0.4686, 0.001);
    EXPECT_EQ(stats.saturated, 0.0);

    ASSERT_EQ(image_.width(), kWidth);
    ASSERT_EQ(image_.height(), kHeight);
    // Gray: neutral chroma.
    EXPECT_NEAR(image_.u()[0], 128, 2);
    EXPECT_NEAR(image_.v()[0], 128, 2);
}

TEST(SoftIspZoneTest, Zones) {
    // Red on the left half, gray on the right; 16x16 pixels per zone.
    constexpr int kWidth = 256;
    constexpr int kHeight = 192;
    const BayerFormat bayer = *GetBayerFormat(V4L2_PIX_FMT_SGRBG8);
    auto data = Mosaic(bayer, kWidth, kHeight, 128, 128, 128);
    const auto red = Mosaic(bayer, kWidth, kHeight, 255, 128, 128);
    for (int y = 0; y < kHeight; ++y) {
        std::copy_n(red.begin() + y * kWidth, kWidth / 2, data.begin() + y * kWidth);
    }
    CaptureFormat format;
    format.fourcc = V4L2_PIX_FMT_SGRBG8;
    format.width = kWidth;
    format.height = kHeight;
    format.planes = {{kWidth, kWidth * kHeight}};
    CapturedFrame frame;
    frame.planes = {{data.data(), data.size()}};
    for (const SoftIsp::Scale scale : {SoftIsp::kFull, SoftIsp::kHalf, SoftIsp::Scale{2, 3}}) {
        SoftIsp isp;
        isp.SetScale(scale);
        I420Image image;
        ASSERT_TRUE(isp.Process(format, frame, {}, &image));
        const IspStats& stats = isp.stats();
        ASSERT_EQ(stats.zones.size(),
                  static_cast<size_t>(IspStats::kZoneColumns * IspStats::kZoneRows));
        for (int row = 0; row < IspStats::kZoneRows; ++row) {
            for (int column = 0; column < IspStats::kZoneColumns; ++column) {
                const IspZone& zone = stats.zones[row * IspStats::kZoneColumns + column];
                EXPECT_NEAR(zone.green, 0.4686, 0.001) << row << "," << column;
                if (column < IspStats::kZoneColumns / 2) {
                    EXPECT_EQ(zone.saturated, 0.25) << row << "," << column;
                    EXPECT_NEAR(zone.red, 1.0, 0.001) << row << "," << column;
                } else {
                    EXPECT_EQ(zone.saturated, 0.0) << row << "," << column;
                    EXPECT_NEAR(zone.red, 0.4686, 0.001) << row << "," << column;
                }
            }
        }
        EXPECT_NEAR(stats.red, (1.0 + 0.4686) / 2, 0.001);
    }
}

TEST(SoftIspDenoiseTest, SmoothsNoiseKeepsEdges) {
    // Dark left half, bright right half, with noise.
    constexpr int kWidth = 128;
    constexpr int kHeight = 96;
    std::vector<uint8_t> data(kWidth * kHeight);
    uint32_t seed = 1;
    for (int y = 0; y < kHeight; ++y) {
        for (int x = 0; x < kWidth; ++x) {
            seed = seed * 1103515245 + 12345;
            const int noise = static_cast<int>((seed >> 16) % 25) - 12;
            data[y * kWidth + x] = static_cast<uint8_t>((x < kWidth / 2 ? 60 : 180) + noise);
        }
    }
    CaptureFormat format;
    format.fourcc = V4L2_PIX_FMT_SGRBG8;
    format.width = kWidth;
    format.height = kHeight;
    format.planes = {{kWidth, kWidth * kHeight}};
    CapturedFrame frame;
    frame.planes = {{data.data(), data.size()}};
    IspParams params;
    params.analogue_gain = 4.0;

    auto run = [&](float denoise, double* noise, double* step) {
        IspTuning tuning;
        tuning.luma_denoise = denoise;
        SoftIsp isp(tuning);
        I420Image image;
        ASSERT_TRUE(isp.Process(format, frame, params, &image));
        double sum = 0.0, squares = 0.0, left = 0.0, right = 0.0;
        int count = 0;
        for (int y = 8; y < kHeight - 8; ++y) {
            const uint8_t* row = image.y() + y * image.y_stride();
            for (int x = 8; x < kWidth / 2 - 8; ++x) {
                sum += row[x];
                squares += row[x] * row[x];
                ++count;
            }
            left += row[kWidth / 2 - 4];
            right += row[kWidth / 2 + 3];
        }
        const double mean = sum / count;
        *noise = std::sqrt(squares / count - mean * mean);
        *step = (right - left) / (kHeight - 16);
    };
    double noise, step, raw_noise, raw_step;
    run(0.0f, &raw_noise, &raw_step);
    run(4.0f, &noise, &step);
    EXPECT_LT(noise, raw_noise * 0.8);
    EXPECT_NEAR(step, raw_step, raw_step * 0.05);
}

TEST_F(SoftIspTest, WhiteBalanceGains) {
    // Too red and not blue enough, until balanced.
    Run(200, 100, 50);
    const uint8_t v_unbalanced = image_.v()[0];
    EXPECT_GT(isp_.stats().red, isp_.stats().green);
    EXPECT_LT(isp_.stats().blue, isp_.stats().green);

    IspParams params;
    params.red_gain = isp_.stats().green / isp_.stats().red;
    params.blue_gain = isp_.stats().green / isp_.stats().blue;
    Run(200, 100, 50, params);
    EXPECT_LT(image_.v()[0], v_unbalanced);
    EXPECT_NEAR(image_.u()[0], 128, 3);
    EXPECT_NEAR(image_.v()[0], 128, 3);
    // The statistics do not depend on the gains.
    EXPECT_GT(isp_.stats().red, isp_.stats().green);
}

TEST(ToneCurveTest, Points) {
    EXPECT_EQ(ToneCurve(0.3, 0.2, {}), ToneCurve(0.3, 0.2));
    const std::vector<float> curve = {0.0f, 0.5f, 0.5f, 1.0f, 0.8f, 0.0f};
    EXPECT_NEAR(ToneCurve(0.0, 0.2, curve), 0.5, 1e-6);
    EXPECT_NEAR(ToneCurve(0.25, 0.2, curve), 0.75, 1e-6);
    EXPECT_NEAR(ToneCurve(0.5, 0.2, curve), 1.0, 1e-6);
    EXPECT_NEAR(ToneCurve(0.65, 0.2, curve), 0.5, 1e-6);
    EXPECT_NEAR(ToneCurve(1.0, 0.2, curve), 0.0, 1e-6);

    // Sampled closely enough to look the same.
    const auto points = SampleToneCurve([](double linear) { return ToneCurve(linear, 0.15); });
    for (int i = 0; i <= 1000; ++i) {
        EXPECT_NEAR(ToneCurve(i / 1000.0, 0.0, points), ToneCurve(i / 1000.0, 0.15), 0.004) << i;
    }
}

TEST_F(SoftIspTest, Look) {
    Run(128, 128, 128);
    const int luma = image_.y()[0];

    // All of them the same curve, then one of its own for red.
    IspParams params;
    params.look.curves.fill({0.0f, 0.0f, 1.0f, 1.0f});
    Run(128, 128, 128, params);
    EXPECT_NEAR(image_.y()[0], 16 + 0.4686 * 220, 2);
    EXPECT_NEAR(image_.v()[0], 128, 1);
    params.look.curves[0] = {0.0f, 1.0f, 1.0f, 1.0f};
    Run(128, 128, 128, params);
    EXPECT_GT(image_.v()[0], 160);

    // Only red is left.
    params.look = {};
    params.look.ccm = {1, 0, 0, 0, 0, 0, 0, 0, 0};
    Run(128, 128, 128, params);
    EXPECT_GT(image_.v()[0], 160);
    EXPECT_LT(image_.y()[0], luma / 2);

    Run(128, 128, 128);
    EXPECT_EQ(image_.y()[0], luma);
    EXPECT_NEAR(image_.v()[0], 128, 2);
}

TEST(SoftIspLookTest, StepsOff) {
    constexpr int kWidth = 64;
    constexpr int kHeight = 48;
    std::vector<uint8_t> data(kWidth * kHeight);
    for (int i = 0; i < kWidth * kHeight; ++i) {
        data[i] = static_cast<uint8_t>(100 + (i / kWidth / 8 % 2) * 40 + i * 7 % 11);
    }
    CaptureFormat format;
    format.fourcc = V4L2_PIX_FMT_SGRBG8;
    format.width = kWidth;
    format.height = kHeight;
    format.planes = {{kWidth, kWidth * kHeight}};
    CapturedFrame frame;
    frame.planes = {{data.data(), data.size()}};
    const auto process = [&](SoftIsp* isp, const IspLook& look) {
        IspParams params;
        params.look = look;
        I420Image image;
        EXPECT_TRUE(isp->Process(format, frame, params, &image));
        std::vector<uint8_t> pixels;
        for (int y = 0; y < kHeight; ++y) {
            pixels.insert(pixels.end(), image.y() + y * image.y_stride(),
                          image.y() + y * image.y_stride() + kWidth);
        }
        for (int y = 0; y < kHeight / 2; ++y) {
            pixels.insert(pixels.end(), image.u() + y * image.uv_stride(),
                          image.u() + y * image.uv_stride() + kWidth / 2);
        }
        return pixels;
    };
    IspTuning tuning;
    tuning.ccm = {1, 0, 0, 0, 1, 0, 0, 0, 1};
    SoftIsp plain(tuning);
    tuning.sharpen = 1.0f;
    tuning.luma_denoise = 4.0f;
    tuning.chroma_denoise = 2;
    LensShading shading;
    shading.columns = 2;
    shading.rows = 2;
    for (auto& gains : shading.gains) gains = {1.0f, 2.0f, 1.0f, 2.0f};
    tuning.lens_shading = shading;
    SoftIsp tuned(tuning);

    const auto reference = process(&plain, {});
    const auto all = process(&tuned, {});
    for (const auto& [denoise, sharpen, shade] :
         {std::array<bool, 3>{false, true, true}, {true, false, true}, {true, true, false}}) {
        IspLook look;
        look.denoise = denoise;
        look.sharpen = sharpen;
        look.shading = shade;
        const auto image = process(&tuned, look);
        EXPECT_NE(image, all);
        EXPECT_NE(image, reference);
    }
    EXPECT_EQ(process(&tuned, {.shading = false, .denoise = false, .sharpen = false}), reference);
    EXPECT_EQ(process(&tuned, {}), all);
}

TEST_F(SoftIspTest, SceneLookBiases) {
    Run(128, 128, 128);
    const int base_y = image_.y()[0];
    const int base_u = image_.u()[0];
    const int base_v = image_.v()[0];

    IspParams warm;
    warm.look.wb_scale = {1.28f, 0.72f};
    Run(128, 128, 128, warm);
    EXPECT_GT(image_.v()[0], base_v + 5);
    EXPECT_LT(image_.u()[0], base_u - 5);
    // Statistics stay unbiased by wb_scale so AWB does not fight the scene bias.
    EXPECT_NEAR(isp_.stats().red, isp_.stats().green, 0.001);
    EXPECT_NEAR(isp_.stats().blue, isp_.stats().green, 0.001);

    Run(180, 120, 80);
    const int base_chroma = std::abs(image_.v()[0] - 128);
    IspParams vivid;
    vivid.look.saturation_scale = 1.4f;
    Run(180, 120, 80, vivid);
    EXPECT_GT(std::abs(image_.v()[0] - 128), base_chroma + 3);

    Run(40, 40, 40);
    const int dark_plain = image_.y()[0];
    IspParams punchy;
    punchy.look.contrast_delta = 0.4f;
    Run(40, 40, 40, punchy);
    EXPECT_LT(image_.y()[0], dark_plain);
    EXPECT_LT(base_y, 235);
}

TEST(SoftIspHotPixelTest, RemovesIsolatedHotAndColdPreservesEdgesAndCheckerboard) {
    constexpr int kWidth = 64;
    constexpr int kHeight = 48;
    const auto make_frame = [&](const std::function<uint16_t(int, int)>& pixel) {
        std::vector<uint8_t> data(static_cast<size_t>(kWidth) * kHeight * 2);
        for (int y = 0; y < kHeight; ++y) {
            for (int x = 0; x < kWidth; ++x) {
                const uint16_t v = pixel(x, y);
                const size_t i = (static_cast<size_t>(y) * kWidth + x) * 2;
                data[i] = static_cast<uint8_t>(v & 0xff);
                data[i + 1] = static_cast<uint8_t>(v >> 8);
            }
        }
        return data;
    };
    const auto run = [&](const std::vector<uint8_t>& data, IspLook::HotPixelMode mode,
                         SoftIsp::Scale scale = SoftIsp::kFull) {
        CaptureFormat format;
        format.fourcc = V4L2_PIX_FMT_SRGGB10;
        format.width = kWidth;
        format.height = kHeight;
        format.planes = {{kWidth * 2, static_cast<uint32_t>(data.size())}};
        CapturedFrame frame;
        frame.planes = {{data.data(), data.size()}};
        IspTuning tuning;
        tuning.black_level = 64;
        SoftIsp isp(tuning);
        isp.SetScale(scale);
        IspParams params;
        params.look.hot_pixel = mode;
        I420Image image;
        EXPECT_TRUE(isp.Process(format, frame, params, &image));
        return image;
    };

    // Flat field with one isolated hot pixel and one dead pixel (different Bayer colours).
    const auto flat = make_frame([](int, int) { return 300; });
    const auto defective = make_frame([](int x, int y) {
        if (x == 20 && y == 16) return uint16_t{1023};  // hot red
        if (x == 41 && y == 31) return uint16_t{64};    // cold blue
        return uint16_t{300};
    });
    const I420Image ref = run(flat, IspLook::HotPixelMode::kOff);
    const I420Image off = run(defective, IspLook::HotPixelMode::kOff);
    const I420Image fast = run(defective, IspLook::HotPixelMode::kFast);
    const I420Image hq = run(defective, IspLook::HotPixelMode::kHighQuality);
    EXPECT_GT(std::abs(off.y()[16 * off.y_stride() + 20] - ref.y()[16 * ref.y_stride() + 20]), 50);
    EXPECT_GT(std::abs(off.y()[31 * off.y_stride() + 41] - ref.y()[31 * ref.y_stride() + 41]), 20);
    for (const I420Image* img : {&fast, &hq}) {
        for (int y = 0; y < kHeight; ++y) {
            for (int x = 0; x < kWidth; ++x) {
                EXPECT_EQ(img->y()[y * img->y_stride() + x], ref.y()[y * ref.y_stride() + x])
                        << y << "," << x;
            }
        }
    }
    // Half-resolution software ISP path also suppresses the hot pixel.
    const I420Image half_ref = run(flat, IspLook::HotPixelMode::kOff, SoftIsp::kHalf);
    const I420Image half_fast = run(defective, IspLook::HotPixelMode::kFast, SoftIsp::kHalf);
    EXPECT_EQ(half_fast.y()[8 * half_fast.y_stride() + 10],
              half_ref.y()[8 * half_ref.y_stride() + 10]);

    // Milder hot pixel (+5% full scale) is removed by HIGH_QUALITY, left by FAST.
    const auto mild = make_frame([](int x, int y) {
        return (x == 20 && y == 16) ? uint16_t{348} : uint16_t{300};
    });
    const I420Image mild_fast = run(mild, IspLook::HotPixelMode::kFast);
    const I420Image mild_hq = run(mild, IspLook::HotPixelMode::kHighQuality);
    EXPECT_GT(mild_fast.y()[16 * mild_fast.y_stride() + 20],
              ref.y()[16 * ref.y_stride() + 20] + 2);
    EXPECT_EQ(mild_hq.y()[16 * mild_hq.y_stride() + 20], ref.y()[16 * ref.y_stride() + 20]);

    // Sharp step edge and 1x1, 2x2, 4x4 checkerboards are completely untouched.
    for (const int pattern : {0, 1, 2, 4}) {
        const auto chart = make_frame([pattern](int x, int y) {
            const bool hi = pattern == 0 ? x >= kWidth / 2 : ((x / pattern) + (y / pattern)) % 2 == 0;
            return hi ? uint16_t{900} : uint16_t{150};
        });
        const I420Image chart_off = run(chart, IspLook::HotPixelMode::kOff);
        const I420Image chart_hq = run(chart, IspLook::HotPixelMode::kHighQuality);
        for (int y = 0; y < kHeight; ++y) {
            for (int x = 0; x < kWidth; ++x) {
                EXPECT_EQ(chart_hq.y()[y * chart_hq.y_stride() + x],
                          chart_off.y()[y * chart_off.y_stride() + x])
                        << "pattern=" << pattern << " " << y << "," << x;
            }
        }
    }
    EXPECT_EQ(HotPixelThreshold(IspLook::HotPixelMode::kOff, 1.0, {}), 0);
}

TEST_F(SoftIspTest, Clipped) {
    Run(255, 255, 255);
    EXPECT_EQ(isp_.stats().saturated, 1.0);
}

TEST_F(SoftIspTest, ShortFrame) {
    CaptureFormat format;
    format.fourcc = V4L2_PIX_FMT_SGRBG8;
    format.width = kWidth;
    format.height = kHeight;
    format.planes = {{kWidth, kWidth * kHeight}};
    std::vector<uint8_t> data(kWidth);
    CapturedFrame frame;
    frame.planes = {{data.data(), data.size()}};
    EXPECT_FALSE(isp_.Process(format, frame, {}, &image_));
}

TEST(SoftIspUnpackTest, Samples) {
    // Rows of 6 samples with 4 bytes of padding.
    constexpr uint32_t kWidth = 6;
    constexpr uint32_t kHeight = 4;
    constexpr uint32_t kStride = 2 * kWidth + 4;
    std::vector<uint8_t> data(kStride * kHeight, 0xff);
    UninitializedVector<uint16_t> expected;
    for (uint32_t y = 0; y < kHeight; ++y) {
        for (uint32_t x = 0; x < kWidth; ++x) {
            const uint16_t sample = 100 * y + x;
            data[y * kStride + 2 * x] = sample & 0xff;
            data[y * kStride + 2 * x + 1] = sample >> 8;
            expected.push_back(sample);
        }
    }
    CaptureFormat format;
    format.fourcc = V4L2_PIX_FMT_SRGGB10;
    format.width = kWidth;
    format.height = kHeight;
    format.planes = {{kStride, kStride * kHeight}};
    CapturedFrame frame;
    frame.planes = {{data.data(), data.size()}};
    SoftIsp isp;
    RawImage raw;
    ASSERT_TRUE(isp.Unpack(format, frame, &raw));
    EXPECT_EQ(raw.size, (Size{kWidth, kHeight}));
    EXPECT_EQ(raw.samples, expected);
}

TEST_F(SoftIspTest, HalfResolution) {
    isp_.SetScale(SoftIsp::kHalf);
    Run(128, 128, 128);
    EXPECT_EQ(image_.width(), kWidth / 2);
    EXPECT_EQ(image_.height(), kHeight / 2);
    EXPECT_NEAR(isp_.stats().green, 0.4686, 0.001);
    EXPECT_NEAR(image_.u()[0], 128, 2);
    EXPECT_NEAR(image_.v()[0], 128, 2);
}

TEST_F(SoftIspTest, RoiMatchesFullFrameDemosaicAndStats) {
    constexpr int kWidth = 64;
    constexpr int kHeight = 64;
    const BayerFormat bayer = *GetBayerFormat(V4L2_PIX_FMT_SRGGB10);
    std::vector<uint8_t> data(static_cast<size_t>(kWidth) * kHeight * 2);
    for (int y = 0; y < kHeight; ++y) {
        for (int x = 0; x < kWidth; ++x) {
            const BayerColor color = bayer.ColorAt(x, y);
            int value = 120 + x * 8 + y * 6;
            if (color == BayerColor::kRed) value += 90;
            if (color == BayerColor::kBlue) value -= 40;
            if (y == 4 && x < 8) value = 1020;
            const uint16_t sample = static_cast<uint16_t>(std::clamp(value, 0, 1023));
            const size_t idx = (static_cast<size_t>(y) * kWidth + x) * 2;
            data[idx] = static_cast<uint8_t>(sample & 0xff);
            data[idx + 1] = static_cast<uint8_t>(sample >> 8);
        }
    }
    CaptureFormat format;
    format.fourcc = V4L2_PIX_FMT_SRGGB10;
    format.width = kWidth;
    format.height = kHeight;
    format.planes = {{kWidth * 2, static_cast<uint32_t>(data.size())}};
    CapturedFrame frame;
    frame.planes = {{data.data(), data.size()}};

    IspTuning tuning;
    tuning.black_level = 64;
    tuning.lens_shading = LensShading{
            .columns = 2,
            .rows = 2,
            .gains = {{{1.0f, 1.3f, 1.1f, 1.4f},
                       {1.0f, 1.1f, 1.0f, 1.2f},
                       {1.0f, 1.1f, 1.0f, 1.2f},
                       {1.0f, 1.2f, 1.2f, 1.5f}}},
    };
    IspParams params;
    params.red_gain = 1.2;
    params.blue_gain = 1.4;
    params.digital_gain = 1.1;

    SoftIsp full_isp(tuning);
    I420Image full_img;
    ASSERT_TRUE(full_isp.Process(format, frame, params, &full_img));

    const Rect roi = {16, 16, 32, 32};
    SoftIsp roi_isp(tuning);
    roi_isp.SetScale(SoftIsp::kHalf);
    I420Image roi_img;
    ASSERT_TRUE(roi_isp.Process(format, frame, params, &roi_img, roi));

    EXPECT_EQ(roi_img.size(), (Size{32, 32}));
    for (int y = 2; y < roi.height - 2; ++y) {
        for (int x = 2; x < roi.width - 2; ++x) {
            const uint8_t full_y =
                    full_img.y()[(roi.y + y) * full_img.y_stride() + (roi.x + x)];
            const uint8_t roi_y = roi_img.y()[y * roi_img.y_stride() + x];
            EXPECT_NEAR(roi_y, full_y, 2) << "y=" << y << " x=" << x;
        }
    }
    for (int y = 1; y < roi.height / 2 - 1; ++y) {
        for (int x = 1; x < roi.width / 2 - 1; ++x) {
            const int fi = (roi.y / 2 + y) * full_img.uv_stride() + (roi.x / 2 + x);
            const int ri = y * roi_img.uv_stride() + x;
            EXPECT_NEAR(roi_img.u()[ri], full_img.u()[fi], 2) << "u y=" << y << " x=" << x;
            EXPECT_NEAR(roi_img.v()[ri], full_img.v()[fi], 2) << "v y=" << y << " x=" << x;
        }
    }

    const IspStats& full_stats = full_isp.stats();
    const IspStats& roi_stats = roi_isp.stats();
    ASSERT_TRUE(roi_stats.valid);
    EXPECT_NEAR(roi_stats.red, full_stats.red, 1e-9);
    EXPECT_NEAR(roi_stats.green, full_stats.green, 1e-9);
    EXPECT_NEAR(roi_stats.blue, full_stats.blue, 1e-9);
    EXPECT_NEAR(roi_stats.saturated, full_stats.saturated, 1e-9);
    ASSERT_EQ(roi_stats.zones.size(), full_stats.zones.size());
    for (size_t i = 0; i < full_stats.zones.size(); ++i) {
        EXPECT_NEAR(roi_stats.zones[i].red, full_stats.zones[i].red, 1e-9) << i;
        EXPECT_NEAR(roi_stats.zones[i].green, full_stats.zones[i].green, 1e-9) << i;
        EXPECT_NEAR(roi_stats.zones[i].blue, full_stats.zones[i].blue, 1e-9) << i;
        EXPECT_NEAR(roi_stats.zones[i].saturated, full_stats.zones[i].saturated, 1e-9) << i;
    }
}

TEST_F(SoftIspTest, TwoThirdsResolution) {
    isp_.SetScale({2, 3});
    Run(128, 128, 128);
    EXPECT_EQ(image_.width(), kWidth * 2 / 3);
    EXPECT_EQ(image_.height(), kHeight * 2 / 3);
    EXPECT_NEAR(isp_.stats().green, 0.4686, 0.001);
    EXPECT_NEAR(image_.u()[0], 128, 2);
    EXPECT_NEAR(image_.v()[0], 128, 2);
}

TEST(SoftIspFocusTest, RawMatchesProcessed) {
    constexpr int kWidth = 1440;
    constexpr int kHeight = 1080;
    auto measure = [&](int contrast, bool half, double* processed,
                       const IspParams& params = {}) -> std::optional<double> {
        std::vector<uint8_t> data(kWidth * kHeight);
        for (int y = 0; y < kHeight; ++y) {
            for (int x = 0; x < kWidth; ++x) {
                const bool on = ((x / 16) + (y / 16)) % 2 == 0;
                data[y * kWidth + x] = static_cast<uint8_t>(110 + (on ? contrast : -contrast));
            }
        }
        CaptureFormat format;
        format.fourcc = V4L2_PIX_FMT_SGRBG8;
        format.width = kWidth;
        format.height = kHeight;
        format.planes = {{kWidth, kWidth * kHeight}};
        CapturedFrame frame;
        frame.planes = {{data.data(), data.size()}};
        SoftIsp isp;
        isp.SetScale(half ? SoftIsp::kHalf : SoftIsp::kFull);
        const Rect window = {180, 135, 360, 270};
        const auto raw = isp.FocusMeasure(format, frame, params, window);
        I420Image image;
        EXPECT_TRUE(isp.Process(format, frame, params, &image));
        *processed = FocusMeasure(image, window);
        return raw;
    };
    double processed;
    const auto sharp = measure(60, true, &processed);
    ASSERT_TRUE(sharp.has_value());
    EXPECT_GT(*sharp, 0.0);
    EXPECT_NEAR(*sharp, processed, processed * 0.1);
    const auto soft = measure(10, true, &processed);
    ASSERT_TRUE(soft.has_value());
    EXPECT_NEAR(*soft, processed, processed * 0.1);
    EXPECT_GT(*sharp, 2 * *soft);
    EXPECT_FALSE(measure(60, false, &processed).has_value());
    IspParams gained;
    gained.analogue_gain = 16.0;
    const auto high = measure(60, true, &processed, gained);
    ASSERT_TRUE(high.has_value());
    EXPECT_GT(*high, 0.0);
}

TEST(IspTuningTest, Parse) {
    const auto tuning = ParseIspTuning(
            "# comment\n"
            "black_level 64\n"
            "gain_model sony 1024\n"
            "ccm 1.5 -0.25 -0.25 -0.25 1.5 -0.25 -0.25 -0.25 1.5\n"
            "lsc_grid 2 2\n"
            "lsc_r 1 2 3 4\n"
            "lsc_gr 1 1 1 1\n"
            "lsc_gb 1 1 1 1\n"
            "lsc_b 4 3 2 1\n"
            "contrast 0.2\n"
            "sharpen 0.5 3\n"
            "chroma_denoise 2\n"
            "sensitivity 2880 2154 2.04\n"
            "af_range 100 600\n"
            "af_settle 7.5\n"
            "lens 3.93 1.7 64.8\n"
            "awb_locus 0.86 0.30 0.47 0.57 0.60 0.36\n"
            "luma_denoise 3.5\n"
            "flash_ratio 4.7\n"
            "noise_grain 5760 4312 0.8\n"
            "magnification 1.98\n"
            "unknown 1\n",
            "test");
    ASSERT_TRUE(tuning.has_value());
    EXPECT_EQ(tuning->black_level, 64);
    EXPECT_EQ(tuning->gain_model.kind, GainModel::Kind::kSony);
    EXPECT_EQ(tuning->gain_model.base, 1024);
    ASSERT_TRUE(tuning->ccm.has_value());
    EXPECT_FLOAT_EQ((*tuning->ccm)[0], 1.5f);
    ASSERT_TRUE(tuning->lens_shading.has_value());
    EXPECT_TRUE(tuning->lens_shading->Valid());
    EXPECT_FLOAT_EQ(tuning->lens_shading->gains[3][0], 4.0f);
    EXPECT_FLOAT_EQ(tuning->contrast, 0.2f);
    EXPECT_FLOAT_EQ(tuning->sharpen, 0.5f);
    EXPECT_EQ(tuning->sharpen_threshold, 3);
    EXPECT_EQ(tuning->chroma_denoise, 2);
    EXPECT_DOUBLE_EQ(tuning->Sensitivity(2880, 2154), 2.04);
    EXPECT_DOUBLE_EQ(tuning->Sensitivity(5760, 4312), 1.0);
    ASSERT_TRUE(tuning->focus_range.has_value());
    EXPECT_EQ(tuning->focus_range->infinity, 100);
    EXPECT_EQ(tuning->focus_range->macro, 600);
    EXPECT_EQ(tuning->focus_settle_ns, 7'500'000);
    ASSERT_TRUE(tuning->lens.has_value());
    EXPECT_FLOAT_EQ(tuning->lens->focal_length, 3.93f);
    EXPECT_FLOAT_EQ(tuning->lens->aperture, 1.7f);
    EXPECT_FLOAT_EQ(tuning->lens->horizontal_fov, 64.8f);
    EXPECT_FLOAT_EQ(tuning->luma_denoise, 3.5f);
    EXPECT_DOUBLE_EQ(tuning->flash_ratio, 4.7);
    EXPECT_FLOAT_EQ(tuning->Grain(5760, 4312), 0.8f);
    EXPECT_FLOAT_EQ(tuning->Grain(2880, 2156), 0.0f);
    EXPECT_EQ(tuning->magnification, 1.98f);
    ASSERT_EQ(tuning->white_locus.size(), 3u);
    EXPECT_DOUBLE_EQ(tuning->white_locus[0].red, 0.47);
    EXPECT_DOUBLE_EQ(tuning->white_locus[2].blue, 0.30);

    EXPECT_TRUE(ParseIspTuning("awb_locus 0.5 0.5\n", "test")->white_locus.empty());
    EXPECT_TRUE(ParseIspTuning("awb_locus 0.5 0.5 0.6\n", "test")->white_locus.empty());
    EXPECT_TRUE(ParseIspTuning("awb_locus 0.5 0.5 0.6 -1\n", "test")->white_locus.empty());
    EXPECT_FALSE(ParseIspTuning("lens 0 1.7 64.8\n", "test")->lens.has_value());
    EXPECT_FALSE(ParseIspTuning("lens 3.93 1.7 180\n", "test")->lens.has_value());
    EXPECT_FALSE(ParseIspTuning("lens 3.93 1.7\n", "test")->lens.has_value());
}

TEST(GainModelTest, Sony) {
    const GainModel sony{GainModel::Kind::kSony, 1024};
    EXPECT_DOUBLE_EQ(*sony.Factor(0, 0), 1.0);
    EXPECT_DOUBLE_EQ(*sony.Factor(512, 0), 2.0);
    EXPECT_EQ(sony.Value(2.0, 0), 512);
    EXPECT_EQ(sony.Value(1.0, 0), 0);
    const GainModel linear;
    EXPECT_DOUBLE_EQ(*linear.Factor(256, 128), 2.0);
    EXPECT_EQ(linear.Value(2.0, 128), 256);
}

IspStats Stats(double luminance, double saturated = 0.0) {
    return {.valid = true,
            .red = luminance,
            .green = luminance,
            .blue = luminance,
            .saturated = saturated};
}

class Isp3ATest : public ::testing::Test {
  protected:
    void SetUp() override {
        sensor_.controls()[V4L2_CID_EXPOSURE] = 100;
        sensor_.ranges()[V4L2_CID_EXPOSURE] = {4, 1000, 1, 100};
        sensor_.controls()[V4L2_CID_ANALOGUE_GAIN] = 128;
        sensor_.ranges()[V4L2_CID_ANALOGUE_GAIN] = {128, 1024, 1, 128};
        isp_3a_.Start();
    }

    // Feeds the same statistics until AE has applied a change and waited
    // for it.
    void Step(const IspStats& stats) {
        for (int i = 0; i <= Isp3A::kSettleFrames; ++i) isp_3a_.Update(stats);
    }

    int32_t exposure() { return *sensor_.GetControl(V4L2_CID_EXPOSURE); }
    int32_t gain() { return *sensor_.GetControl(V4L2_CID_ANALOGUE_GAIN); }

    FakeVideoDevice sensor_{FakeVideoDevice::UvcInfo("v4l-subdev0", "/sys/devices/test"), {}};
    Isp3A isp_3a_{&sensor_};
};

TEST_F(Isp3ATest, GrayWorld) {
    isp_3a_.SetLocks(/*ae=*/true, /*awb=*/false);
    isp_3a_.Update({.valid = true, .red = 0.1, .green = 0.2, .blue = 0.4});
    EXPECT_DOUBLE_EQ(isp_3a_.params().red_gain, 2.0);
    EXPECT_DOUBLE_EQ(isp_3a_.params().blue_gain, 0.5);
    // Then gradually.
    isp_3a_.Update({.valid = true, .red = 0.2, .green = 0.2, .blue = 0.2});
    EXPECT_GT(isp_3a_.params().red_gain, 1.0);
    EXPECT_LT(isp_3a_.params().red_gain, 2.0);
}

// The stock imx576 locus.
const std::vector<WhitePoint> kLocus = {{0.315, 0.87}, {0.4703, 0.572}, {0.53, 0.4654},
                                        {0.6002, 0.3619}, {0.8624, 0.3044}, {1.2057, 0.2243}};

IspStats ZoneStats(const std::vector<std::pair<IspZone, int>>& areas) {
    IspStats stats;
    stats.valid = true;
    for (const auto& [zone, count] : areas) {
        for (int i = 0; i < count; ++i) stats.zones.push_back(zone);
        stats.red += zone.red * count;
        stats.green += zone.green * count;
        stats.blue += zone.blue * count;
    }
    const double zones = static_cast<double>(stats.zones.size());
    stats.red /= zones;
    stats.green /= zones;
    stats.blue /= zones;
    return stats;
}

IspZone Zone(double green, double red_ratio, double blue_ratio, double saturated = 0.0) {
    return {.red = green * red_ratio, .green = green, .blue = green * blue_ratio,
            .saturated = saturated};
}

TEST(Isp3AWhiteBalanceTest, BrightNeutralZonesWin) {
    // Mostly dim wood, some bright white, a little clipped lamp.
    const auto stats = ZoneStats({{Zone(0.1, 0.77, 0.38), 120},
                                  {Zone(0.25, 0.62, 0.48), 60},
                                  {Zone(0.9, 1.2, 0.2, 0.5), 12}});
    for (const auto& locus : {std::vector<WhitePoint>{}, kLocus}) {
        Isp3A isp_3a(nullptr, {}, locus);
        isp_3a.SetLocks(/*ae=*/true, /*awb=*/false);
        isp_3a.Update(stats);
        EXPECT_NEAR(isp_3a.params().red_gain, 1 / 0.62, 0.03) << locus.size();
        EXPECT_NEAR(isp_3a.params().blue_gain, 1 / 0.48, 0.05) << locus.size();
    }
}

TEST(Isp3AWhiteBalanceTest, ColouredSceneStaysNearLocus) {
    // All green grass: gray world would turn it gray.
    const auto stats = ZoneStats({{Zone(0.2, 0.3, 0.3), 192}});
    Isp3A gray_world(nullptr);
    gray_world.SetLocks(true, false);
    gray_world.Update(stats);
    EXPECT_NEAR(gray_world.params().red_gain, 1 / 0.3, 0.01);

    Isp3A isp_3a(nullptr, {}, kLocus);
    isp_3a.SetLocks(true, false);
    isp_3a.Update(stats);
    // Within kLocusOffset (0.2 in log) of a daylight to fluorescent light.
    EXPECT_LT(isp_3a.params().red_gain, 1 / 0.47 * 1.25);
    EXPECT_LT(isp_3a.params().blue_gain, 1 / 0.36 * 1.25);
    EXPECT_GT(isp_3a.params().red_gain, 1 / 0.6 / 1.25);
}

TEST(Isp3AWhiteBalanceTest, NoUsableZonesFallsBackToFrame) {
    const auto stats = ZoneStats({{Zone(0.9, 0.5, 0.5, 0.5), 192}});
    Isp3A isp_3a(nullptr);
    isp_3a.SetLocks(true, false);
    isp_3a.Update(stats);
    EXPECT_NEAR(isp_3a.params().red_gain, 2.0, 0.01);
    EXPECT_NEAR(isp_3a.params().blue_gain, 2.0, 0.01);
}

TEST(Isp3AWhiteBalanceTest, BrightCoolScreenInDimRoomKeepsRoomNeutral) {
    const std::vector<WhitePoint> d65_locus = {
            {0.4703, 0.572}, {0.53, 0.4654}, {0.6002, 0.3619}, {0.8624, 0.3044}, {1.2057, 0.2243}};
    const auto stats = ZoneStats({{Zone(0.02, 0.60, 0.36), 152}, {Zone(0.60, 0.28, 0.95), 40}});
    Isp3A isp_3a(nullptr, {}, d65_locus);
    isp_3a.SetLocks(true, false);
    isp_3a.Update(stats);
    EXPECT_NEAR(isp_3a.params().red_gain, 1.0 / 0.60, 0.05);
    EXPECT_NEAR(isp_3a.params().blue_gain, 1.0 / 0.36, 0.1);
}

TEST(Isp3AWhiteBalanceTest, FullFrameBlueScreenClampsToCoolLocusEnd) {
    const std::vector<WhitePoint> d65_locus = {
            {0.4703, 0.572}, {0.53, 0.4654}, {0.6002, 0.3619}, {0.8624, 0.3044}, {1.2057, 0.2243}};
    const auto stats = ZoneStats({{Zone(0.50, 0.22, 1.10), 192}});
    Isp3A isp_3a(nullptr, {}, d65_locus);
    isp_3a.SetLocks(true, false);
    isp_3a.Update(stats);
    EXPECT_LE(isp_3a.params().red_gain, 1.0 / 0.4703 + 0.01);
    EXPECT_GE(isp_3a.params().blue_gain, 1.0 / 0.572 - 0.01);
}

TEST(Isp3AWhiteBalanceTest, SaturatedRedClampsToWarmLocusEnd) {
    const std::vector<WhitePoint> d65_locus = {
            {0.4703, 0.572}, {0.53, 0.4654}, {0.6002, 0.3619}, {0.8624, 0.3044}, {1.2057, 0.2243}};
    const auto stats = ZoneStats({{Zone(0.40, 1.60, 0.15), 192}});
    Isp3A isp_3a(nullptr, {}, d65_locus);
    isp_3a.SetLocks(true, false);
    isp_3a.Update(stats);
    EXPECT_GE(isp_3a.params().red_gain, 1.0 / 1.2057 - 0.01);
    EXPECT_LE(isp_3a.params().blue_gain, Isp3A::kMaxWhiteBalanceGain);
}

TEST(Isp3AWhiteBalanceTest, SkinFractionShiftIsContinuous) {
    const std::vector<WhitePoint> d65_locus = {
            {0.4703, 0.572}, {0.53, 0.4654}, {0.6002, 0.3619}, {0.8624, 0.3044}, {1.2057, 0.2243}};
    double previous = 0.0;
    double max_step = 0.0;
    for (int skin = 76; skin <= 116; skin += 4) {
        const auto stats =
                ZoneStats({{Zone(0.25, 0.53, 0.47), 192 - skin}, {Zone(0.25, 0.77, 0.33), skin}});
        Isp3A isp_3a(nullptr, {}, d65_locus);
        isp_3a.SetLocks(true, false);
        isp_3a.Update(stats);
        if (skin > 76) max_step = std::max(max_step, std::abs(isp_3a.params().red_gain - previous));
        previous = isp_3a.params().red_gain;
    }
    EXPECT_LT(max_step, 0.10);
}

TEST(Isp3AWhiteBalanceTest, HighlightClippingTransitionIsSmooth) {
    const std::vector<WhitePoint> d65_locus = {
            {0.4703, 0.572}, {0.53, 0.4654}, {0.6002, 0.3619}, {0.8624, 0.3044}, {1.2057, 0.2243}};
    double previous = 0.0;
    double max_step = 0.0;
    for (int i = 0; i <= 24; ++i) {
        const double sat = i * 0.001;
        const auto stats =
                ZoneStats({{Zone(0.70, 0.53, 0.47, sat), 20}, {Zone(0.15, 0.72, 0.35), 172}});
        Isp3A isp_3a(nullptr, {}, d65_locus);
        isp_3a.SetLocks(true, false);
        isp_3a.Update(stats);
        if (i > 0) max_step = std::max(max_step, std::abs(isp_3a.params().red_gain - previous));
        previous = isp_3a.params().red_gain;
    }
    EXPECT_LT(max_step, 0.15);
}

TEST(Isp3AWhiteBalanceTest, TemporalFilterRejectsFlickerAndAdaptsToLightChange) {
    const std::vector<WhitePoint> d65_locus = {
            {0.4703, 0.572}, {0.53, 0.4654}, {0.6002, 0.3619}, {0.8624, 0.3044}, {1.2057, 0.2243}};
    Isp3A isp_3a(nullptr, {}, d65_locus);
    isp_3a.SetLocks(true, false);
    const auto base = ZoneStats({{Zone(0.2, 0.60, 0.36), 192}});
    isp_3a.Update(base);
    const double initial_red = isp_3a.params().red_gain;
    ASSERT_NEAR(initial_red, 1.0 / 0.60, 0.01);

    const std::vector<IspStats> flicker = {ZoneStats({{Zone(0.2, 0.53, 0.47), 192}}),
                                           ZoneStats({{Zone(0.2, 0.60, 0.36), 192}}),
                                           ZoneStats({{Zone(0.2, 0.69, 0.33), 192}})};
    for (int i = 0; i < 45; ++i) {
        isp_3a.Update(flicker[i % flicker.size()]);
        EXPECT_NEAR(isp_3a.params().red_gain, initial_red, 0.03);
    }

    const auto daylight = ZoneStats({{Zone(0.2, 0.4703, 0.572), 192}});
    for (int i = 0; i < 60; ++i) isp_3a.Update(daylight);
    EXPECT_NEAR(isp_3a.params().red_gain, 1.0 / 0.4703, 0.08);
    EXPECT_NEAR(isp_3a.params().blue_gain, 1.0 / 0.572, 0.08);
}

TEST(Isp3AWhiteBalanceTest, InitialGainsUseWhiteLocusMidpoint) {
    Isp3A no_locus(nullptr);
    EXPECT_DOUBLE_EQ(no_locus.params().red_gain, 1.0);
    EXPECT_DOUBLE_EQ(no_locus.params().blue_gain, 1.0);

    const std::vector<WhitePoint> d65_locus = {
            {0.4703, 0.572}, {0.53, 0.4654}, {0.6002, 0.3619}, {0.8624, 0.3044}, {1.2057, 0.2243}};
    Isp3A isp_3a(nullptr, {}, d65_locus);
    EXPECT_NEAR(isp_3a.params().red_gain, 1.0 / 0.6002, 0.001);
    EXPECT_NEAR(isp_3a.params().blue_gain, 1.0 / 0.3619, 0.001);

    isp_3a.SetLocks(true, false);
    isp_3a.Update(ZoneStats({{Zone(0.2, 0.4703, 0.572), 192}}));
    EXPECT_NEAR(isp_3a.params().red_gain, 1.0 / 0.4703, 0.001);
    EXPECT_NEAR(isp_3a.params().blue_gain, 1.0 / 0.572, 0.001);
}

TEST(Isp3AWhiteBalanceTest, AwbHoldsWhileAeSettles) {
    FakeVideoDevice sensor(FakeVideoDevice::UvcInfo("v4l-subdev0", "/sys/devices/test"), {});
    sensor.controls()[V4L2_CID_EXPOSURE] = 100;
    sensor.ranges()[V4L2_CID_EXPOSURE] = {4, 1000, 1, 100};
    sensor.controls()[V4L2_CID_ANALOGUE_GAIN] = 128;
    sensor.ranges()[V4L2_CID_ANALOGUE_GAIN] = {128, 1024, 1, 128};
    Isp3A isp_3a(&sensor);
    isp_3a.Start();
    isp_3a.SetLocks(/*ae=*/false, /*awb=*/false);

    isp_3a.Update({.valid = true, .red = 0.02, .green = 0.02, .blue = 0.02});
    const double initial_red = isp_3a.params().red_gain;
    ASSERT_NEAR(initial_red, 1.0, 0.01);

    for (int i = 0; i < Isp3A::kSettleFrames; ++i) {
        isp_3a.Update({.valid = true, .red = 0.09, .green = 0.18, .blue = 0.18});
        EXPECT_DOUBLE_EQ(isp_3a.params().red_gain, initial_red);
    }

    isp_3a.Update({.valid = true, .red = 0.09, .green = 0.18, .blue = 0.18});
    EXPECT_GT(isp_3a.params().red_gain, initial_red);
}

TEST(Isp3AWhiteBalanceTest, PresetModesSelectOrderedGainsAndResumeAuto) {
    const std::vector<WhitePoint> d65_locus = {
            {0.4703, 0.572}, {0.53, 0.4654}, {0.6002, 0.3619}, {0.8624, 0.3044}, {1.2057, 0.2243}};
    Isp3A isp_3a(nullptr, {}, d65_locus);
    isp_3a.SetLocks(/*ae=*/true, /*awb=*/false);

    isp_3a.SetAwbMode(Isp3A::AwbMode::kShade);
    const IspParams shade = isp_3a.params();
    isp_3a.SetAwbMode(Isp3A::AwbMode::kDaylight);
    const IspParams daylight = isp_3a.params();
    isp_3a.SetAwbMode(Isp3A::AwbMode::kFluorescent);
    const IspParams fluorescent = isp_3a.params();
    isp_3a.SetAwbMode(Isp3A::AwbMode::kIncandescent);
    const IspParams incandescent = isp_3a.params();

    EXPECT_GT(shade.red_gain, daylight.red_gain);
    EXPECT_GT(daylight.red_gain, fluorescent.red_gain);
    EXPECT_GT(fluorescent.red_gain, incandescent.red_gain);
    EXPECT_LT(shade.blue_gain, daylight.blue_gain);
    EXPECT_LT(daylight.blue_gain, fluorescent.blue_gain);
    EXPECT_LT(fluorescent.blue_gain, incandescent.blue_gain);

    isp_3a.Update(ZoneStats({{Zone(0.2, 0.4703, 0.572), 192}}));
    EXPECT_DOUBLE_EQ(isp_3a.params().red_gain, incandescent.red_gain);
    EXPECT_DOUBLE_EQ(isp_3a.params().blue_gain, incandescent.blue_gain);

    isp_3a.SetAwbMode(Isp3A::AwbMode::kAuto);
    isp_3a.Update(ZoneStats({{Zone(0.2, 0.4703, 0.572), 192}}));
    EXPECT_NEAR(isp_3a.params().red_gain, 1.0 / 0.4703, 0.01);
    EXPECT_NEAR(isp_3a.params().blue_gain, 1.0 / 0.572, 0.01);
}

// What a scene of zones with the light `ambient` + `torch` (per unit of
// exposure) looks like.
IspStats Exposed(const std::vector<IspZone>& ambient, const std::vector<IspZone>& torch,
                 double torch_factor, double exposure) {
    IspStats stats;
    stats.valid = true;
    for (size_t i = 0; i < ambient.size(); ++i) {
        const auto level = [&](double IspZone::*color) {
            return (ambient[i].*color + torch_factor * torch[i].*color) * exposure;
        };
        IspZone zone = {level(&IspZone::red), level(&IspZone::green), level(&IspZone::blue)};
        if (std::max({zone.red, zone.green, zone.blue}) > 1.0) zone.saturated = 1.0;
        zone.red = std::min(zone.red, 1.0);
        zone.green = std::min(zone.green, 1.0);
        zone.blue = std::min(zone.blue, 1.0);
        stats.red += zone.red / ambient.size();
        stats.green += zone.green / ambient.size();
        stats.blue += zone.blue / ambient.size();
        stats.saturated += zone.saturated / ambient.size();
        stats.zones.push_back(zone);
    }
    return stats;
}

constexpr size_t kZones = IspStats::kZoneColumns * IspStats::kZoneRows;

TEST(Isp3AFlashTest, MetersTheFlash) {
    const std::vector<IspZone> ambient(kZones, {1e-6, 1e-6, 1e-6});
    const std::vector<IspZone> torch(kZones, {2e-6, 4e-6, 2e-6});
    Isp3A isp_3a(nullptr);
    // Measured at whatever exposure, the result is the same.
    for (const double lit_exposure : {10'000.0, 40'000.0}) {
        const auto flash = isp_3a.MeterFlash(Exposed(ambient, torch, 0, 100'000), 100'000,
                                             Exposed(ambient, torch, 1, lit_exposure),
                                             lit_exposure, 5.0);
        ASSERT_TRUE(flash.has_value());
        // Gray at the target, in the light of the scene with the flash.
        EXPECT_NEAR(flash->exposure * (1e-6 + 5 * 4e-6), Isp3A::kTargetLuminance, 1e-3);
        EXPECT_NEAR(flash->red_gain, 21.0 / 11.0, 0.01);
        EXPECT_NEAR(flash->blue_gain, 21.0 / 11.0, 0.01);
    }

    isp_3a.SetLocks(false, true);
    const auto locked = isp_3a.MeterFlash(Exposed(ambient, torch, 0, 100'000), 100'000,
                                          Exposed(ambient, torch, 1, 10'000), 10'000, 5.0);
    ASSERT_TRUE(locked.has_value());
    EXPECT_DOUBLE_EQ(locked->red_gain, isp_3a.params().red_gain);

    EXPECT_FALSE(isp_3a.MeterFlash({}, 1, Exposed(ambient, torch, 1, 1), 1, 5.0).has_value());
}

TEST(Isp3AFlashTest, FlashOutOfReach) {
    const std::vector<IspZone> ambient(kZones, {2e-6, 2e-6, 2e-6});
    const std::vector<IspZone> none(kZones);
    Isp3A isp_3a(nullptr);
    const auto stats = Exposed(ambient, none, 0, 90'000);
    const auto flash = isp_3a.MeterFlash(stats, 90'000, stats, 90'000, 5.0);
    ASSERT_TRUE(flash.has_value());
    EXPECT_NEAR(flash->exposure, 90'000, 100);
}

TEST(Isp3AFlashTest, NearSubjectDoesNotClip) {
    // A tenth of the frame is close to the flash, the rest far away.
    const std::vector<IspZone> ambient(kZones, {1e-7, 1e-7, 1e-7});
    std::vector<IspZone> torch(kZones);
    std::fill(torch.begin(), torch.begin() + kZones / 10, IspZone{1e-5, 1e-5, 1e-5});
    Isp3A isp_3a(nullptr);
    const auto flash = isp_3a.MeterFlash(Exposed(ambient, torch, 0, 500'000), 500'000,
                                         Exposed(ambient, torch, 1, 20'000), 20'000, 5.0);
    ASSERT_TRUE(flash.has_value());
    EXPECT_NEAR(flash->exposure * 5e-5, 0.7, 0.01);
}

TEST(Isp3AFlashTest, ClippedWindowIsNotTheFlash) {
    // A window that clips in both frames, in a dim room the flash lights.
    std::vector<IspZone> ambient(kZones, {1e-6, 1e-6, 1e-6});
    std::fill(ambient.begin(), ambient.begin() + kZones / 5, IspZone{1e-3, 1e-3, 1e-3});
    std::vector<IspZone> torch(kZones, {1e-6, 1e-6, 1e-6});
    Isp3A isp_3a(nullptr);
    const auto flash = isp_3a.MeterFlash(Exposed(ambient, torch, 0, 50'000), 50'000,
                                         Exposed(ambient, torch, 1, 5'000), 5'000, 5.0);
    ASSERT_TRUE(flash.has_value());
    // The window gets no worse, and the room gets the light of the flash.
    EXPECT_LE(flash->exposure, 50'000);
    EXPECT_GT(flash->exposure, 25'000);
}

TEST_F(Isp3ATest, Flash) {
    isp_3a_.SetTotalExposure(800);
    const double red = isp_3a_.params().red_gain;
    isp_3a_.BeginFlash(Isp3A::FlashExposure{200, 1.5, 1.7});
    EXPECT_EQ(exposure(), 200);
    EXPECT_DOUBLE_EQ(isp_3a_.params().red_gain, 1.5);
    // Its frames do not count.
    for (int i = 0; i < 5; ++i) Step(Stats(0.9, 0.5));
    EXPECT_EQ(exposure(), 200);
    isp_3a_.EndFlash(800);
    EXPECT_EQ(exposure(), 800);
    EXPECT_DOUBLE_EQ(isp_3a_.params().red_gain, red);
    Step(Stats(0.9));
    EXPECT_LT(exposure(), 800);
}

TEST(Isp3AWhiteBalanceTest, Settled) {
    const std::vector<WhitePoint> locus = {{0.4703, 0.572}, {0.6002, 0.3619}, {1.2057, 0.2243}};
    Isp3A isp_3a(nullptr, {}, locus);
    isp_3a.SetLocks(true, false);
    EXPECT_FALSE(isp_3a.awb_settled());
    isp_3a.Update(ZoneStats({{Zone(0.2, 0.6002, 0.3619), 192}}));
    EXPECT_TRUE(isp_3a.awb_settled());

    const auto daylight = ZoneStats({{Zone(0.2, 0.4703, 0.572), 192}});
    for (int i = 0; i < 10; ++i) isp_3a.Update(daylight);
    EXPECT_FALSE(isp_3a.awb_settled());
    for (int i = 0; i < 300; ++i) isp_3a.Update(daylight);
    EXPECT_TRUE(isp_3a.awb_settled());

    // A black frame tells nothing, there is nothing to wait for.
    Isp3A dark(nullptr, {}, locus);
    dark.Update(ZoneStats({{Zone(0.0, 1.0, 1.0), 192}}));
    EXPECT_TRUE(dark.awb_settled());
}

TEST(Isp3AWhiteBalanceTest, ManualGains) {
    Isp3A isp_3a(nullptr, {}, {{0.5, 0.6}, {1.0, 0.3}});
    isp_3a.SetAwbMode(Isp3A::AwbMode::kDaylight);
    const IspParams preset = isp_3a.params();
    IspStats stats;
    stats.valid = true;
    stats.red = stats.green = stats.blue = 0.18;

    // Off keeps what was there.
    isp_3a.SetAwbMode(Isp3A::AwbMode::kOff);
    isp_3a.Update(stats);
    EXPECT_EQ(isp_3a.params().red_gain, preset.red_gain);
    EXPECT_EQ(isp_3a.params().blue_gain, preset.blue_gain);
    isp_3a.SetWhiteBalance(1.5, 100.0);
    isp_3a.Update(stats);
    EXPECT_EQ(isp_3a.params().red_gain, 1.5);
    EXPECT_EQ(isp_3a.params().blue_gain, Isp3A::kMaxWhiteBalanceGain);
}

TEST_F(Isp3ATest, ConvergedDoesNothing) {
    isp_3a_.Update(Stats(Isp3A::kTargetLuminance * 1.05));
    EXPECT_EQ(exposure(), 100);
    EXPECT_EQ(gain(), 128);
    EXPECT_EQ(isp_3a_.params().digital_gain, 1.0);
    EXPECT_TRUE(isp_3a_.ae_settled());
}

TEST_F(Isp3ATest, AeSettledTracksConvergenceAndLimits) {
    EXPECT_FALSE(isp_3a_.ae_settled());
    isp_3a_.Update(Stats(Isp3A::kTargetLuminance / 4));
    EXPECT_FALSE(isp_3a_.ae_settled());
    for (int i = 0; i < 10; ++i) isp_3a_.Update(Stats(Isp3A::kTargetLuminance));
    EXPECT_TRUE(isp_3a_.ae_settled());

    for (int i = 0; i < 20; ++i) Step(Stats(0.001));
    EXPECT_EQ(exposure(), 1000);
    EXPECT_EQ(gain(), 1024);
    EXPECT_DOUBLE_EQ(isp_3a_.params().digital_gain, Isp3A::kMaxDigitalGain);
    EXPECT_TRUE(isp_3a_.ae_settled());

    isp_3a_.SetLocks(true, false);
    isp_3a_.Update(Stats(0.001));
    EXPECT_TRUE(isp_3a_.ae_settled());
}

TEST_F(Isp3ATest, DarkRaisesExposureThenGain) {
    Step(Stats(Isp3A::kTargetLuminance / 4));
    EXPECT_GT(exposure(), 100);
    EXPECT_EQ(gain(), 128);

    // Pitch dark: exposure, then gain, then digital gain run out.
    for (int i = 0; i < 20; ++i) Step(Stats(0.001));
    EXPECT_EQ(exposure(), 1000);
    EXPECT_EQ(gain(), 1024);
    EXPECT_DOUBLE_EQ(isp_3a_.params().analogue_gain, 1024.0 / 128.0);
    EXPECT_DOUBLE_EQ(isp_3a_.params().digital_gain, Isp3A::kMaxDigitalGain);
}

TEST_F(Isp3ATest, ClippedLowersExposure) {
    Step(Stats(Isp3A::kTargetLuminance, /*saturated=*/0.3));
    EXPECT_LT(exposure(), 100);
}

TEST_F(Isp3ATest, WaitsForChangesToShow) {
    isp_3a_.Update(Stats(Isp3A::kTargetLuminance / 4));
    const int32_t changed = exposure();
    EXPECT_NE(changed, 100);
    // The next frames still show the old exposure.
    isp_3a_.Update(Stats(Isp3A::kTargetLuminance / 4));
    EXPECT_EQ(exposure(), changed);
}

TEST_F(Isp3ATest, Locked) {
    isp_3a_.SetLocks(true, true);
    isp_3a_.Update({.valid = true, .red = 0.01, .green = 0.02, .blue = 0.04});
    EXPECT_EQ(exposure(), 100);
    EXPECT_EQ(isp_3a_.params().red_gain, 1.0);
}

TEST_F(Isp3ATest, ExposureCompensationShiftsTarget) {
    isp_3a_.SetExposureCompensation(1.0);
    Step(Stats(Isp3A::kTargetLuminance));
    EXPECT_GT(exposure(), 100);

    const int32_t bright_exposure = exposure();
    isp_3a_.SetExposureCompensation(-1.0);
    Step(Stats(Isp3A::kTargetLuminance));
    EXPECT_LT(exposure(), bright_exposure);
}

TEST_F(Isp3ATest, MeteringRegionOnly) {
    // Bright on the left, just right on the right.
    IspStats stats;
    stats.valid = true;
    stats.zones.assign(IspStats::kZoneColumns * IspStats::kZoneRows, IspZone{0.18, 0.18, 0.18});
    for (size_t i = 0; i < stats.zones.size(); ++i) {
        if (i % IspStats::kZoneColumns < IspStats::kZoneColumns / 2) {
            stats.zones[i] = {0.9, 0.9, 0.9};
        }
    }
    stats.red = stats.green = stats.blue = 0.54;
    isp_3a_.SetLocks(/*ae=*/false, /*awb=*/true);
    const int32_t before = exposure();
    isp_3a_.SetMeteringRegion(Isp3A::MeteringRegion{0.5, 0.0, 1.0, 1.0, 1.0});
    for (int i = 0; i < 5; ++i) Step(stats);
    EXPECT_EQ(exposure(), before);
    isp_3a_.SetMeteringRegion(Isp3A::MeteringRegion{0.5, 0.0, 1.0, 1.0});
    for (int i = 0; i < 5; ++i) Step(stats);
    EXPECT_LT(exposure(), before);
}

TEST_F(Isp3ATest, MeteringRegionPrioritizesSelectedZones) {
    IspStats stats;
    stats.valid = true;
    stats.zones.resize(IspStats::kZoneColumns * IspStats::kZoneRows);
    for (int r = 0; r < IspStats::kZoneRows; ++r) {
        for (int c = 0; c < IspStats::kZoneColumns; ++c) {
            const double v = c < IspStats::kZoneColumns / 2 ? 0.36 : 0.04;
            stats.zones[r * IspStats::kZoneColumns + c] = {v, v, v, 0.0};
            stats.red += v;
            stats.green += v;
            stats.blue += v;
        }
    }
    const double n = static_cast<double>(stats.zones.size());
    stats.red /= n;
    stats.green /= n;
    stats.blue /= n;

    isp_3a_.SetLocks(/*ae=*/false, /*awb=*/true);
    isp_3a_.SetMeteringRegion(Isp3A::MeteringRegion{0.5, 0.0, 1.0, 1.0});
    Step(stats);
    EXPECT_GT(exposure(), 100);
    const int32_t dark_exposure = exposure();

    isp_3a_.SetMeteringRegion(Isp3A::MeteringRegion{0.0, 0.0, 0.5, 1.0});
    Step(stats);
    EXPECT_LT(exposure(), dark_exposure);
}

TEST_F(Isp3ATest, LowLightBoostRaisesDigitalGainAndTracksState) {
    isp_3a_.SetLowLightBoost(true);
    for (int i = 0; i < 20; ++i) Step(Stats(0.001));
    EXPECT_EQ(exposure(), 1000);
    EXPECT_EQ(gain(), 1024);
    EXPECT_DOUBLE_EQ(isp_3a_.params().digital_gain, Isp3A::kMaxLowLightDigitalGain);
    EXPECT_TRUE(isp_3a_.low_light_boost_active());

    isp_3a_.SetLowLightBoost(false);
    EXPECT_DOUBLE_EQ(isp_3a_.params().digital_gain, Isp3A::kMaxDigitalGain);
    EXPECT_FALSE(isp_3a_.low_light_boost_active());
}

TEST_F(Isp3ATest, ManualExposureAppliesControlsAndIgnoresStats) {
    isp_3a_.SetManualExposure(true, 250, 4.0, 2.0);
    EXPECT_EQ(exposure(), 250);
    EXPECT_EQ(gain(), 512);
    EXPECT_DOUBLE_EQ(isp_3a_.params().analogue_gain, 4.0);
    EXPECT_DOUBLE_EQ(isp_3a_.params().digital_gain, 2.0);
    EXPECT_TRUE(isp_3a_.ae_settled());

    // Auto exposure must not touch controls while manual mode is active.
    Step(Stats(0.001));
    EXPECT_EQ(exposure(), 250);
    EXPECT_EQ(gain(), 512);
    EXPECT_DOUBLE_EQ(isp_3a_.params().digital_gain, 2.0);

    // Resuming auto exposure reacts to stats again.
    isp_3a_.SetManualExposure(false);
    Step(Stats(0.001));
    EXPECT_GT(exposure(), 250);
}

TEST_F(Isp3ATest, TotalExposure) {
    EXPECT_DOUBLE_EQ(isp_3a_.TotalExposure(), 100.0);
    // Twice the exposure fits in the exposure range.
    isp_3a_.SetTotalExposure(200.0);
    EXPECT_EQ(exposure(), 200);
    EXPECT_EQ(gain(), 128);
    // Beyond it the gain makes up the rest.
    isp_3a_.SetTotalExposure(4000.0);
    EXPECT_EQ(exposure(), 1000);
    EXPECT_EQ(gain(), 512);
    EXPECT_DOUBLE_EQ(isp_3a_.TotalExposure(), 4000.0);
}

TEST_F(Isp3ATest, LongFramesInTheDark) {
    sensor_.controls()[V4L2_CID_VBLANK] = 200;
    sensor_.ranges()[V4L2_CID_VBLANK] = {200, 5000, 1, 200};
    sensor_.ranges()[V4L2_CID_ANALOGUE_GAIN] = {128, 2048, 1, 128};
    isp_3a_.Start();
    isp_3a_.SetLongestExposure(2000);
    // The frames stay as they are up to a gain of 8.
    isp_3a_.SetTotalExposure(8000.0);
    EXPECT_EQ(exposure(), 1000);
    EXPECT_EQ(gain(), 1024);
    EXPECT_EQ(isp_3a_.extra_lines(), 0);
    isp_3a_.SetTotalExposure(12000.0);
    EXPECT_EQ(exposure(), 1500);
    EXPECT_EQ(gain(), 1024);
    EXPECT_EQ(*sensor_.GetControl(V4L2_CID_VBLANK), 700);
    isp_3a_.SetTotalExposure(32000.0);
    EXPECT_EQ(exposure(), 2000);
    EXPECT_EQ(gain(), 2048);
    EXPECT_EQ(isp_3a_.extra_lines(), 1000);
    // A fixed frame rate: back to normal frames, also when well exposed.
    isp_3a_.SetLongestExposure(1000);
    Step(Stats(Isp3A::kTargetLuminance / isp_3a_.params().digital_gain));
    EXPECT_EQ(exposure(), 1000);
    EXPECT_EQ(*sensor_.GetControl(V4L2_CID_VBLANK), 200);
}

TEST_F(Isp3ATest, ManualFrameDuration) {
    sensor_.controls()[V4L2_CID_VBLANK] = 200;
    sensor_.ranges()[V4L2_CID_VBLANK] = {200, 5000, 1, 200};
    isp_3a_.Start();
    isp_3a_.SetManualExposure(true, 100);
    isp_3a_.SetShortestFrame(700);
    EXPECT_EQ(exposure(), 100);
    EXPECT_EQ(*sensor_.GetControl(V4L2_CID_VBLANK), 900);
    // The exposure makes them longer still.
    isp_3a_.SetManualExposure(true, 2500);
    EXPECT_EQ(isp_3a_.extra_lines(), 1500);
    isp_3a_.SetManualExposure(true, 100);
    EXPECT_EQ(isp_3a_.extra_lines(), 700);
    // Back to auto exposure.
    isp_3a_.SetShortestFrame(0);
    EXPECT_EQ(*sensor_.GetControl(V4L2_CID_VBLANK), 200);
    // Streaming again has normal frames.
    isp_3a_.SetShortestFrame(700);
    isp_3a_.ResetFrameLength();
    EXPECT_EQ(*sensor_.GetControl(V4L2_CID_VBLANK), 200);
}

TEST_F(Isp3ATest, LongManualExposure) {
    sensor_.controls()[V4L2_CID_VBLANK] = 200;
    sensor_.ranges()[V4L2_CID_VBLANK] = {200, 5000, 1, 200};
    isp_3a_.Start();
    isp_3a_.SetManualExposure(true, 4000);
    EXPECT_EQ(exposure(), 4000);
    EXPECT_EQ(*sensor_.GetControl(V4L2_CID_VBLANK), 3200);
    EXPECT_EQ(isp_3a_.manual_changes(), 1);
    isp_3a_.SetManualExposure(true, 4000);
    EXPECT_EQ(isp_3a_.manual_changes(), 1);
    // More than the sensor can do.
    isp_3a_.SetManualExposure(true, 9000);
    EXPECT_EQ(exposure(), 5800);
    EXPECT_EQ(*sensor_.GetControl(V4L2_CID_VBLANK), 5000);
    isp_3a_.ResetFrameLength();
    EXPECT_EQ(exposure(), 1000);
    EXPECT_EQ(*sensor_.GetControl(V4L2_CID_VBLANK), 200);
    EXPECT_EQ(isp_3a_.extra_lines(), 0);
}

TEST_F(Isp3ATest, AvoidsFlicker) {
    isp_3a_.SetFlickerPeriod(300.0);
    isp_3a_.SetTotalExposure(1000.0);
    EXPECT_EQ(exposure(), 900);
    EXPECT_NEAR(isp_3a_.TotalExposure(), 1000.0, 10.0);
    isp_3a_.SetTotalExposure(500.0);
    EXPECT_EQ(exposure(), 300);
    // Bright: no way around it.
    isp_3a_.SetTotalExposure(200.0);
    EXPECT_EQ(exposure(), 200);
}

TEST_F(Isp3ATest, SceneExposureCapAndShadowLiftScale) {
    isp_3a_.SetLocks(/*ae=*/false, /*awb=*/true);
    isp_3a_.SetMaxExposure(250);
    for (int i = 0; i < 20; ++i) Step(Stats(0.01));
    EXPECT_EQ(exposure(), 250);
    EXPECT_GT(gain(), 128);

    // Half dark (0.04) and half bright (0.32) keeps mean at 0.18 so AE holds
    // digital gain at 1.0 while shadow lift responds to the dark half.
    IspStats contrast;
    contrast.valid = true;
    contrast.zones.resize(IspStats::kZoneColumns * IspStats::kZoneRows);
    for (size_t i = 0; i < contrast.zones.size(); ++i) {
        const double v = i % IspStats::kZoneColumns < IspStats::kZoneColumns / 2 ? 0.04 : 0.32;
        contrast.zones[i] = {v, v, v, 0.0};
    }
    contrast.red = contrast.green = contrast.blue = 0.18;
    Isp3A plain(nullptr);
    Isp3A boosted(nullptr);
    boosted.SetShadowLiftScale(1.8);
    for (int i = 0; i < 40; ++i) {
        plain.Update(contrast);
        boosted.Update(contrast);
    }
    EXPECT_GT(boosted.params().shadow_lift, plain.params().shadow_lift + 0.3);
}

TEST(Isp3AWithoutSensorTest, DigitalGainOnly) {
    Isp3A isp_3a(nullptr);
    isp_3a.Start();
    isp_3a.Update(Stats(Isp3A::kTargetLuminance / 2));
    EXPECT_GT(isp_3a.params().digital_gain, 1.0);
    Isp3A bright(nullptr);
    bright.Start();
    bright.Update(Stats(Isp3A::kTargetLuminance * 2));
    EXPECT_LT(bright.params().digital_gain, 1.0);
}

}  // namespace
}  // namespace aidl::android::hardware::camera::mainline
