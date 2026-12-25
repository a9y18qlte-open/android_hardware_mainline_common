/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#include <linux/videodev2.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <functional>
#include <memory>

#include <gtest/gtest.h>

#include "stab/GlWarper.h"
#include "stab/VideoStabilization.h"

namespace aidl::android::hardware::camera::mainline {
namespace {

constexpr int64_t kMs = 1'000'000;

WarpMesh Part(double x, double y, double width, double height) {
    WarpMesh mesh;
    for (int row = 0; row <= WarpMesh::kRows; ++row) {
        for (int column = 0; column <= WarpMesh::kColumns; ++column) {
            mesh.points.push_back({static_cast<float>(x + width * column / WarpMesh::kColumns),
                                   static_cast<float>(y + height * row / WarpMesh::kRows)});
        }
    }
    return mesh;
}

// Smooth enough that interpolation does not change it.
double Luma(double x, double y) {
    return 128 + 50 * std::sin(x * 0.05) + 40 * std::cos(y * 0.07 + x * 0.02);
}

I420Image Scene(Size size, const std::function<double(double, double)>& luma) {
    I420Image image;
    image.Resize(size.width, size.height);
    for (int y = 0; y < size.height; ++y) {
        for (int x = 0; x < size.width; ++x) {
            image.y()[y * image.y_stride() + x] =
                    static_cast<uint8_t>(std::lround(luma(x + 0.5, y + 0.5)));
        }
    }
    for (int y = 0; y < size.height / 2; ++y) {
        for (int x = 0; x < size.width / 2; ++x) {
            image.u()[y * image.uv_stride() + x] = static_cast<uint8_t>(40 + x * 100 / size.width);
            image.v()[y * image.uv_stride() + x] =
                    static_cast<uint8_t>(130 + y * 100 / size.height);
        }
    }
    return image;
}

class GlWarperTest : public ::testing::Test {
  protected:
    void SetUp() override {
        warper_ = GlWarper::Create();
        if (warper_ == nullptr) GTEST_SKIP() << "no GPU";
    }

    std::unique_ptr<GlWarper> warper_;
};

TEST_F(GlWarperTest, Plain) {
    const Size size = {640, 360};
    const I420Image image = Scene(size, Luma);
    ASSERT_TRUE(warper_->SetImage(image));
    I420Image out;
    ASSERT_TRUE(warper_->Draw(Part(0, 0, 1, 1), size, &out));
    ASSERT_EQ(out.size(), size);
    int wrong = 0;
    for (int i = 0; i < 640 * 360; ++i) wrong += std::abs(out.y()[i] - image.y()[i]) > 1;
    for (int i = 0; i < 320 * 180; ++i) {
        wrong += std::abs(out.u()[i] - image.u()[i]) > 1;
        wrong += std::abs(out.v()[i] - image.v()[i]) > 1;
    }
    EXPECT_EQ(wrong, 0);
}

TEST_F(GlWarperTest, Cut) {
    ASSERT_TRUE(warper_->SetImage(Scene({640, 360}, Luma)));
    // Between the pixels, and enlarged or reduced.
    for (const Size size : {Size{320, 180}, Size{480, 270}, Size{160, 90}}) {
        I420Image out;
        ASSERT_TRUE(warper_->Draw(Part(100.25 / 640, 50.5 / 360, 0.5, 0.5), size, &out));
        double worst = 0.0;
        for (int y = 0; y < size.height; ++y) {
            for (int x = 0; x < size.width; ++x) {
                const double expected = Luma(100.25 + (x + 0.5) * 320 / size.width,
                                             50.5 + (y + 0.5) * 180 / size.height);
                worst = std::max(worst,
                                 std::abs(out.y()[y * out.y_stride() + x] - expected));
            }
        }
        EXPECT_LT(worst, 3.0) << size.width;
    }
}

TEST_F(GlWarperTest, OtherSizes) {
    for (const Size size : {Size{642, 362}, Size{2304, 1296}, Size{176, 144}}) {
        ASSERT_TRUE(warper_->SetImage(Scene(size, Luma)));
        I420Image out;
        ASSERT_TRUE(warper_->Draw(Part(0, 0, 1, 1), size, &out));
        const size_t last = static_cast<size_t>(size.width) * size.height - 1;
        EXPECT_NEAR(out.y()[last], Luma(size.width - 0.5, size.height - 0.5), 2);
    }
}

TEST_F(GlWarperTest, Upscale4k) {
    const Size src_size = {2880, 2152};
    const Rect crop = {0, 266, 2880, 1620};
    const Size dst_size = {3840, 2160};
    const I420Image image = Scene(src_size, Luma);
    ASSERT_TRUE(warper_->SetImage(image));
    I420Image out;
    ASSERT_TRUE(warper_->Draw(GlWarper::CropMesh(src_size, crop), dst_size, &out));
    ASSERT_EQ(out.size(), dst_size);
    double worst_y = 0.0;
    for (int y = 0; y < dst_size.height; y += 67) {
        for (int x = 0; x < dst_size.width; x += 97) {
            const double expected = Luma(crop.x + (x + 0.5) * crop.width / dst_size.width,
                                         crop.y + (y + 0.5) * crop.height / dst_size.height);
            worst_y = std::max(worst_y,
                               std::abs(out.y()[y * out.y_stride() + x] - expected));
        }
    }
    EXPECT_LT(worst_y, 3.0);
    // Check bottom-right corner and chroma match crop geometry (no black border).
    const size_t corner = static_cast<size_t>(dst_size.height - 1) * out.y_stride() +
                          (dst_size.width - 1);
    EXPECT_NEAR(out.y()[corner], Luma(crop.x + crop.width - 0.5, crop.y + crop.height - 0.5), 3.0);
    const size_t mid_c = static_cast<size_t>(dst_size.height / 4) * out.uv_stride() +
                         (dst_size.width / 4);
    EXPECT_NEAR(out.u()[mid_c], 40 + (src_size.width / 4) * 100 / src_size.width, 3.0);
    EXPECT_NEAR(out.v()[mid_c], 130 + (src_size.height / 4) * 100 / src_size.height, 3.0);
}

// A camera that shakes, looking at a vertical edge in the middle.
TEST_F(GlWarperTest, SteadyVideo) {
    CameraCandidate candidate;
    candidate.internal = true;
    FormatDescription format;
    format.fourcc = V4L2_PIX_FMT_YUYV;
    format.sizes = {{640, 360, {{1, 30}}}};
    candidate.formats = {format};
    const auto description = CameraDescription::Create(candidate);
    ASSERT_NE(description, nullptr);
    auto track = std::make_shared<GyroTrack>();
    VideoStabilization stabilization(*description, std::move(warper_), track, nullptr);

    // About the vertical axis of the device, which is that of the image.
    const auto rate = [](double t) { return 0.25 * std::sin(2 * M_PI * 4 * t); };
    const auto angle = [](double t) { return -0.25 / (2 * M_PI * 4) * std::cos(2 * M_PI * 4 * t); };
    for (int i = 0; i < 600; ++i) track->Add(i * 5 * kMs + kMs, {0, rate(i * 0.005), 0});

    constexpr int64_t kReadout = 20 * kMs;
    FrameGeometry geometry = {.array_width = 640,
                              .center_x = 320,
                              .center_y = 180,
                              .readout_ns = kReadout,
                              .after_ns = 0};
    double real[2] = {1e9, -1e9};
    double steady[2] = {1e9, -1e9};
    double slant = 0.0;
    for (int i = 0; i < 70; ++i) {
        const int64_t read_out = 100 * kMs + i * 33 * kMs;
        const auto edge = [&](double y) {
            const double t = (read_out - kReadout * (1 - y / 360)) * 1e-9 - 0.001;
            // To the left: the scene goes to the right. The focal length is 640.
            return 320 + 640 * std::tan(angle(t));
        };
        const I420Image image = Scene({640, 360}, [&](double x, double y) {
            return std::clamp(128 + (x - edge(y)) * 12, 40.0, 216.0);
        });
        I420Image out;
        std::vector<VideoStabilization::Output> outputs(1);
        outputs[0].size = {534, 300};
        outputs[0].image = &out;
        stabilization.Warp(image, geometry, read_out, 0, {0, 0, 640, 360}, &outputs);
        ASSERT_TRUE(outputs[0].done);
        const auto find = [](const I420Image& where, int y) {
            const uint8_t* row = where.y() + y * where.y_stride();
            int x = 1;
            while (x < where.width() - 1 && row[x] < 128) ++x;
            return x - (row[x] - 128.0) / std::max(row[x] - row[x - 1], 1);
        };
        if (i < 15) continue;
        real[0] = std::min(real[0], find(image, 180));
        real[1] = std::max(real[1], find(image, 180));
        steady[0] = std::min(steady[0], find(out, 150));
        steady[1] = std::max(steady[1], find(out, 150));
        slant = std::max(slant, std::abs(find(out, 20) - find(out, 280)));
    }
    EXPECT_GT(real[1] - real[0], 11);
    EXPECT_LT(steady[1] - steady[0], (real[1] - real[0]) / 3);
    EXPECT_LT(slant, 0.6);
    EXPECT_TRUE(stabilization.working());
}

}  // namespace
}  // namespace aidl::android::hardware::camera::mainline
