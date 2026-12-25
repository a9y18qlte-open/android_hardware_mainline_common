/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#include <algorithm>
#include <cmath>
#include <functional>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "stab/GyroTrack.h"
#include "stab/Stabilizer.h"
#include "stab/VideoStabilization.h"

namespace aidl::android::hardware::camera::mainline {
namespace {

constexpr int64_t kMs = 1'000'000;
constexpr int64_t kStart = 1'000'000 * kMs;
constexpr int64_t kSample = 5 * kMs;
constexpr int64_t kFrame = 33 * kMs;

using Rate = std::function<Vector3(double)>;

// The motion `rate` (by seconds) for that time.
void Move(GyroTrack* track, const Rate& rate, double seconds) {
    for (int64_t t = 0; t < static_cast<int64_t>(seconds * 1e9); t += kSample) {
        track->Add(kStart + t, rate(t * 1e-9));
    }
}

StabilizerFrame Frame(int number) {
    StabilizerFrame frame;
    frame.size = {2304, 1296};
    frame.focal = 1815;
    frame.center_x = 1152;
    frame.center_y = 648;
    frame.shown = {192, 108, 1920, 1080};
    frame.read_out_ns = kStart + 100 * kMs + number * kFrame;
    frame.readout_time_ns = 15 * kMs;
    frame.exposure_time_ns = 10 * kMs;
    return frame;
}

// Shaking hands.
Vector3 Shake(double t) {
    return {0.10 * std::sin(2 * M_PI * 3.1 * t) + 0.05 * std::sin(2 * M_PI * 7.3 * t),
            0.12 * std::sin(2 * M_PI * 2.3 * t + 1), 0.08 * std::sin(2 * M_PI * 4.7 * t + 2)};
}

TEST(GyroTrackTest, Integrates) {
    GyroTrack track;
    EXPECT_FALSE(track.Covers(kStart, kStart));
    Move(&track, [](double) { return Vector3{0, 0, 1.5}; }, 1.0);
    EXPECT_TRUE(track.Covers(kStart, kStart + 990 * kMs));
    EXPECT_FALSE(track.Covers(kStart - 1, kStart + 990 * kMs));
    EXPECT_FALSE(track.Covers(kStart, kStart + 1000 * kMs));
    const Vector3 half = track.At(kStart + 502 * kMs).ToVector();
    EXPECT_NEAR(half.z, 1.5 * 0.502, 1e-6);
    EXPECT_NEAR(half.x, 0, 1e-9);
    // The order counts: about z, then about the x axis it has then.
    const Rotation turned = Rotation::FromVector({0, 0, M_PI / 2}) *
                            Rotation::FromVector({M_PI / 2, 0, 0});
    const Vector3 up = turned.Apply({0, 1, 0});
    EXPECT_NEAR(up.z, 1, 1e-9);
}

TEST(GyroTrackTest, Gap) {
    GyroTrack track;
    Move(&track, Shake, 0.5);
    track.Add(kStart + 800 * kMs, {});
    EXPECT_FALSE(track.Covers(kStart + 400 * kMs, kStart + 800 * kMs));
    track.Add(kStart + 805 * kMs, {});
    EXPECT_TRUE(track.Covers(kStart + 800 * kMs, kStart + 805 * kMs));
}

TEST(GyroTrackTest, Waits) {
    GyroTrack track;
    track.Add(kStart, {});
    EXPECT_FALSE(track.WaitFor(kStart + 1, 0));
    std::thread later([&] { track.Add(kStart + kSample, {}); });
    EXPECT_TRUE(track.WaitFor(kStart + 1, 2'000 * kMs));
    later.join();
}

TEST(StabilizerTest, WithoutGyroscope) {
    Stabilizer stabilizer(90, false);
    const WarpMesh mesh = stabilizer.Warp(GyroTrack(), Frame(0));
    EXPECT_NEAR(mesh.At(0, 0).x, 192.0 / 2304, 1e-6);
    EXPECT_NEAR(mesh.At(0, 0).y, 108.0 / 1296, 1e-6);
    EXPECT_NEAR(mesh.At(WarpMesh::kColumns, WarpMesh::kRows).x, 2112.0 / 2304, 1e-6);
    EXPECT_NEAR(mesh.At(WarpMesh::kColumns, WarpMesh::kRows).y, 1188.0 / 1296, 1e-6);
}

TEST(StabilizerTest, StandsStill) {
    GyroTrack track;
    // With the error a gyroscope has.
    Move(&track, [](double) { return Vector3{0.004, -0.003, 0.002}; }, 3.0);
    Stabilizer stabilizer(90, false);
    for (int i = 0; i < 80; ++i) {
        const WarpMesh mesh = stabilizer.Warp(track, Frame(i));
        EXPECT_NEAR(mesh.At(8, 12).x * 2304, 1152, 25);
        EXPECT_NEAR(mesh.At(8, 12).y * 1296, 648, 25);
    }
}

// Which way the image goes when the device turns to the left, seen from behind.
void ExpectDirection(int orientation, bool front, double x, double y) {
    constexpr double kAngle = 0.02;
    GyroTrack track;
    Move(&track, [](double t) { return Vector3{0, t > 0.5 && t <= 0.54 ? kAngle / 0.04 : 0, 0}; },
         1.0);
    Stabilizer stabilizer(orientation, front);
    WarpMesh mesh;
    for (int i = 0; i < 16; ++i) mesh = stabilizer.Warp(track, Frame(i));
    // Some of it is given up after that time.
    const double left = 0.6 * kAngle * 1815;
    EXPECT_NEAR(mesh.At(8, 12).x * 2304 - 1152, x * 0.8 * kAngle * 1815, x != 0 ? left / 2 : 1);
    EXPECT_NEAR(mesh.At(8, 12).y * 1296 - 648, y * 0.8 * kAngle * 1815, y != 0 ? left / 2 : 1);
}

TEST(StabilizerTest, Direction) {
    // The scene moves to the right of an upright image.
    ExpectDirection(0, false, 1, 0);
    ExpectDirection(90, false, 0, -1);
    ExpectDirection(180, false, -1, 0);
    ExpectDirection(270, false, 0, 1);
    ExpectDirection(0, true, 1, 0);
    ExpectDirection(270, true, 0, 1);
}

// Turns the axes of the image of a back camera into those of the device.
Vector3 ToDevice(const Vector3& v) {
    return {v.x, -v.y, -v.z};
}

Vector3 ToCamera(const Vector3& v) {
    return {v.x, -v.y, -v.z};
}

TEST(StabilizerTest, RollingShutter) {
    GyroTrack track;
    Move(&track, Shake, 3.0);
    Stabilizer stabilizer(0, false);
    double skew = 0.0;
    double turned = 0.0;
    for (int i = 0; i < 80; ++i) {
        const StabilizerFrame frame = Frame(i);
        const WarpMesh mesh = stabilizer.Warp(track, frame);
        // The time of the middle row, which the smooth camera is for.
        const auto row_time = [&](double y) {
            return frame.read_out_ns - frame.exposure_time_ns / 2 -
                   static_cast<int64_t>((1 - y / frame.size.height) * frame.readout_time_ns);
        };
        const Rotation now = track.At(row_time(648));
        const Vector3 correction = stabilizer.correction();
        turned = std::max(turned, correction.Length());
        for (int row = 0; row <= WarpMesh::kRows; row += 6) {
            for (int column = 0; column <= WarpMesh::kColumns; column += 4) {
                // A point of the scene that the smooth camera sees there.
                const Vector3 ray = {(192 + 120.0 * column - 1152) / 1815,
                                     (108 + 45.0 * row - 648) / 1815, 1};
                const Vector3 scene =
                        now.Apply(ToDevice(Rotation::FromVector(correction).Apply(ray)));
                // Where the real camera has it, in the row that shows it then.
                const auto see = [&](int64_t time) {
                    const Vector3 seen = ToCamera(track.At(time).Inverse().Apply(scene));
                    return std::pair(1152 + 1815 * seen.x / seen.z, 648 + 1815 * seen.y / seen.z);
                };
                double best = 1e9;
                std::pair<double, double> expected;
                for (double y = -50; y < 1350; y += 1) {
                    const auto position = see(row_time(y));
                    if (std::abs(position.second - y) < best) {
                        best = std::abs(position.second - y);
                        expected = position;
                    }
                }
                const auto& point = mesh.At(column, row);
                if (expected.first < 0 || expected.first > 2304 || expected.second < 0 ||
                    expected.second > 1296) {
                    continue;
                }
                EXPECT_NEAR(point.x * 2304, expected.first, 0.5);
                EXPECT_NEAR(point.y * 1296, expected.second, 0.5);
            }
        }
        const auto top = track.At(row_time(0));
        skew = std::max(skew, (top.Inverse() * now).ToVector().Length() * 1815);
    }
    // There was something to correct.
    EXPECT_GT(skew, 2.0);
    EXPECT_GT(turned, 0.005);
}

TEST(StabilizerTest, Steadier) {
    GyroTrack track;
    int64_t moved = 0;
    Stabilizer stabilizer(90, false);
    std::vector<Rotation> real, smooth;
    for (int i = 0; i < 170; ++i) {
        const StabilizerFrame frame = Frame(i);
        for (; kStart + moved <= frame.read_out_ns + 40 * kMs; moved += kSample) {
            track.Add(kStart + moved, Shake(moved * 1e-9));
        }
        stabilizer.Warp(track, frame);
        const Rotation now = track.At(frame.read_out_ns - 5 * kMs - 15 * kMs / 2) *
                             Rotation{0, 1, 0, 0} * Rotation::FromVector({0, 0, M_PI / 2});
        real.push_back(now);
        smooth.push_back(now * Rotation::FromVector(stabilizer.correction()));
    }
    const auto motion = [](const std::vector<Rotation>& path) {
        double sum = 0.0;
        for (size_t i = 21; i < path.size(); ++i) {
            const double angle = (path[i - 1].Inverse() * path[i]).ToVector().Length();
            sum += angle * angle;
        }
        return std::sqrt(sum / (path.size() - 21));
    };
    EXPECT_LT(motion(smooth), motion(real) / 4);
}

TEST(StabilizerTest, StaysInside) {
    GyroTrack track;
    Move(&track,
         [](double t) {
             const Vector3 shake = Shake(t);
             return Vector3{shake.x * 12, shake.y * 12, shake.z * 12};
         },
         3.0);
    Stabilizer stabilizer(90, false);
    for (int i = 0; i < 80; ++i) {
        for (const auto& point : stabilizer.Warp(track, Frame(i)).points) {
            ASSERT_GE(point.x, 0.0f);
            ASSERT_LE(point.x, 1.0f);
            ASSERT_GE(point.y, 0.0f);
            ASSERT_LE(point.y, 1.0f);
        }
    }
}

TEST(StabilizerTest, FollowsTurns) {
    GyroTrack track;
    Move(&track, [](double t) { return Vector3{0, t > 0.5 ? 0.5 : 0, 0}; }, 3.0);
    Stabilizer stabilizer(0, false);
    double before = 0.0;
    for (int i = 0; i < 80; ++i) {
        stabilizer.Warp(track, Frame(i));
        const double correction = stabilizer.correction().y;
        // Not at the edge, and at the speed of the turn.
        if (i > 60) {
            EXPECT_LT(std::abs(correction), 0.09);
            EXPECT_NEAR(correction, before, 0.5 * 0.033 / 5);
        }
        before = correction;
    }
}

TEST(StabilizerTest, Parts) {
    GyroTrack track;
    Move(&track, Shake, 2.0);
    Stabilizer one(90, false);
    Stabilizer two(90, false);
    // The middle of the video, for a preview.
    const Rect square = {612, 108, 1080, 1080};
    for (int i = 0; i < 40; ++i) {
        const StabilizerFrame frame = Frame(i);
        const auto meshes = one.Warp(track, frame, {frame.shown, square});
        ASSERT_EQ(meshes.size(), 2u);
        EXPECT_EQ(meshes[0].At(8, 12).x, two.Warp(track, frame).At(8, 12).x);
        EXPECT_NEAR(meshes[0].At(8, 12).x, meshes[1].At(8, 12).x, 1e-5);
        EXPECT_NEAR(meshes[0].At(8, 0).y, meshes[1].At(8, 0).y, 1e-5);
    }
}

TEST(VideoStabilizationTest, Shown) {
    EXPECT_EQ(VideoStabilization::Shown({0, 0, 2304, 1296}), (Rect{192, 108, 1920, 1080}));
    EXPECT_EQ(VideoStabilization::Shown({100, 100, 600, 360}), (Rect{150, 130, 500, 300}));
}

}  // namespace
}  // namespace aidl::android::hardware::camera::mainline
