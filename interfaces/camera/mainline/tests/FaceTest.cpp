/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#include <algorithm>
#include <memory>
#include <vector>

#include <gtest/gtest.h>

#include "face/FaceDetector.h"
#include "face/FaceFinder.h"
#include "face/FaceTracker.h"
#include "face/PriorityFace.h"
#include "tests/FakeFace.h"

namespace aidl::android::hardware::camera::mainline {
namespace {

constexpr int64_t kSecond = 1'000'000'000;
constexpr int64_t kLook = kSecond / 10;

// Finds what the test puts there, and records how it was asked.
class FakeFinder : public FaceFinder {
  public:
    struct State {
        std::vector<FoundFace> faces;
        std::vector<Rect> windows;
        std::vector<Size> sizes;
    };
    explicit FakeFinder(std::shared_ptr<State> state) : state_(std::move(state)) {}

    std::vector<FoundFace> Find(const GrayImage& image, const Rect& window, int min_eyes,
                                int max_eyes) override {
        state_->windows.push_back(window);
        state_->sizes.push_back(image.size);
        std::vector<FoundFace> found;
        for (const FoundFace& face : state_->faces) {
            if (face.eyes >= min_eyes && face.eyes <= max_eyes && face.x >= window.x &&
                face.x < window.x + window.width && face.y >= window.y &&
                face.y < window.y + window.height) {
                found.push_back(face);
            }
        }
        return found;
    }

  private:
    const std::shared_ptr<State> state_;
};

I420Image ToFrame(const GrayImage& gray) {
    I420Image frame;
    frame.Resize(gray.size.width, gray.size.height);
    std::copy(gray.data.begin(), gray.data.end(), frame.y());
    std::fill(frame.u(), frame.u() + 2 * (static_cast<size_t>(frame.uv_stride()) *
                                          ((gray.size.height + 1) / 2)),
              128);
    return frame;
}

Face At(double x, double y, double size) {
    return {x - size / 2, y - size / 2, x + size / 2, y + size / 2, 80};
}

TEST(FaceFinderTest, FindsFaces) {
    auto finder = FaceFinder::Create(320);
    for (const double eyes : {14.0, 24.0, 40.0, 60.0}) {
        GrayImage image = FlatImage(320, 240);
        DrawFace(150, 90, eyes, 0, &image);
        const auto faces = finder->Find(image, {0, 0, 320, 240}, 10, 160);
        ASSERT_EQ(faces.size(), 1u) << eyes;
        EXPECT_NEAR(faces[0].x, 150, 0.2 * eyes);
        EXPECT_NEAR(faces[0].y, 90, 0.2 * eyes);
        EXPECT_NEAR(faces[0].eyes, eyes, 0.2 * eyes);
        EXPECT_GT(faces[0].confidence, 0.5);
    }
}

TEST(FaceFinderTest, OnlyInTheWindowAndRange) {
    auto finder = FaceFinder::Create(320);
    GrayImage image = FlatImage(320, 240);
    DrawFace(80, 90, 24, 0, &image);
    DrawFace(230, 100, 24, 0, &image);
    EXPECT_EQ(finder->Find(image, {0, 0, 320, 240}, 12, 160).size(), 2u);
    const auto right = finder->Find(image, {161, 20, 159, 200}, 16, 40);
    ASSERT_EQ(right.size(), 1u);
    EXPECT_NEAR(right[0].x, 230, 5);
    EXPECT_NEAR(right[0].y, 100, 5);
    EXPECT_TRUE(finder->Find(image, {0, 0, 320, 240}, 50, 100).empty());
    EXPECT_TRUE(finder->Find(image, {300, 230, 100, 100}, 10, 100).empty());
}

TEST(FaceFinderTest, NothingToFind) {
    auto finder = FaceFinder::Create(320);
    EXPECT_TRUE(finder->Find(FlatImage(320, 240), {0, 0, 320, 240}, 10, 160).empty());
    // Not upright.
    GrayImage image = FlatImage(320, 240);
    DrawFace(160, 120, 30, 1, &image);
    EXPECT_TRUE(finder->Find(image, {0, 0, 320, 240}, 10, 160).empty());
    // Sizes it does not take; it works on afterwards.
    EXPECT_TRUE(finder->Find(FlatImage(321, 240), {0, 0, 321, 240}, 10, 160).empty());
    EXPECT_TRUE(finder->Find(FlatImage(640, 480), {0, 0, 640, 480}, 10, 160).empty());
    EXPECT_TRUE(finder->Find({}, {0, 0, 1, 1}, 10, 160).empty());
    image = FlatImage(320, 240);
    DrawFace(160, 100, 30, 0, &image);
    EXPECT_EQ(finder->Find(image, {0, 0, 320, 240}, 10, 160).size(), 1u);
}

// For every way to mount the sensor and to hold the device: finds the face where it
// is in the image, within a few looks.
TEST(FaceTrackerTest, EveryRotation) {
    const Rect field = {1000, 500, 3200, 2400};
    for (const int orientation : {0, 90, 180, 270}) {
        for (int quarters = 0; quarters < 4; ++quarters) {
            GrayImage image = FlatImage(320, 240);
            DrawFace(200, 110, 26, quarters, &image);
            FaceTracker tracker(FaceFinder::Create(FaceTracker::kMaxSide), orientation);
            int64_t now = kSecond;
            int looks = 0;
            while (tracker.faces().empty() && looks < 12) {
                tracker.Update(image, field, now);
                now = tracker.next_ns();
                ++looks;
            }
            const auto faces = tracker.faces();
            ASSERT_EQ(faces.size(), 1u) << orientation << " " << quarters;
            // The way it is mounted comes first: seen twice.
            if ((quarters * 90 + orientation) % 360 == 0) EXPECT_EQ(looks, 2);
            // The face goes on from the eyes, whichever way that is.
            constexpr double kDown[4][2] = {{0, 1}, {-1, 0}, {0, -1}, {1, 0}};
            const double x = 200 + kDown[quarters][0] * 0.35 * 26;
            const double y = 110 + kDown[quarters][1] * 0.35 * 26;
            EXPECT_NEAR(faces[0].x(), 1000 + 10 * x, 80) << orientation << " " << quarters;
            EXPECT_NEAR(faces[0].y(), 500 + 10 * y, 80) << orientation << " " << quarters;
            EXPECT_GE(faces[0].score, 50);
            EXPECT_LE(faces[0].score, 100);
        }
    }
}

TEST(FaceTrackerTest, FollowsInAWindow) {
    auto state = std::make_shared<FakeFinder::State>();
    FaceTracker tracker(std::make_unique<FakeFinder>(state), 90);
    const GrayImage image = FlatImage(320, 240);
    const Rect field = {0, 0, 320, 240};
    state->faces = {{.x = 100, .y = 150, .eyes = 20, .confidence = 0.53}};
    tracker.Update(image, field, kSecond);
    // Not sure yet.
    EXPECT_TRUE(tracker.faces().empty());
    ASSERT_EQ(state->sizes.back(), (Size{240, 320}));
    EXPECT_EQ(state->windows.back(), (Rect{0, 0, 240, 320}));
    EXPECT_EQ(tracker.next_ns(), kSecond + kLook);

    int64_t now = kSecond;
    for (int i = 0; i < 5; ++i) {
        state->faces[0].x += 5;
        state->windows.clear();
        tracker.Update(image, field, now += kLook);
        ASSERT_EQ(state->windows.size(), 1u);
        EXPECT_LT(state->windows[0].width, 120);
        ASSERT_EQ(tracker.faces().size(), 1u);
    }
    // Turned clockwise, the image's left is at the top.
    EXPECT_NEAR(tracker.faces()[0].x(), 150 + 0.35 * 20, 2);
    EXPECT_NEAR(tracker.faces()[0].y(), 240 - 125, 5);

    // Gone, but not at once.
    state->faces.clear();
    tracker.Update(image, field, now += kLook);
    EXPECT_EQ(tracker.faces().size(), 1u);
    for (int i = 0; i < 4; ++i) tracker.Update(image, field, now += kLook);
    EXPECT_TRUE(tracker.faces().empty());
    // Then it takes its time.
    EXPECT_GT(tracker.next_ns(), now + 2 * kLook);
}

TEST(FaceTrackerTest, OnceIsNotEnough) {
    auto state = std::make_shared<FakeFinder::State>();
    FaceTracker tracker(std::make_unique<FakeFinder>(state), 0);
    const GrayImage image = FlatImage(320, 240);
    state->faces = {{.x = 100, .y = 150, .eyes = 20, .confidence = 0.53}};
    tracker.Update(image, {0, 0, 320, 240}, kSecond);
    state->faces.clear();
    tracker.Update(image, {0, 0, 320, 240}, kSecond + kLook);
    EXPECT_TRUE(tracker.faces().empty());
    EXPECT_GT(tracker.next_ns(), kSecond + 2 * kLook);
}

TEST(FaceTrackerTest, KeepsUpWithTheZoom) {
    auto state = std::make_shared<FakeFinder::State>();
    FaceTracker tracker(std::make_unique<FakeFinder>(state), 0);
    const GrayImage image = FlatImage(320, 240);
    state->faces = {{.x = 200, .y = 113, .eyes = 20, .confidence = 0.53}};
    tracker.Update(image, {0, 0, 3200, 2400}, kSecond);
    tracker.Update(image, {0, 0, 3200, 2400}, kSecond + kLook);
    ASSERT_EQ(tracker.faces().size(), 1u);
    const Face before = tracker.faces()[0];
    // The same face, as it looks at a zoom ratio of 1.25.
    state->faces = {{.x = 210, .y = 111.25, .eyes = 25, .confidence = 0.53}};
    tracker.Update(image, {320, 240, 2560, 1920}, kSecond + 2 * kLook);
    ASSERT_EQ(tracker.faces().size(), 1u);
    EXPECT_NEAR(tracker.faces()[0].x(), before.x(), 10);
    EXPECT_NEAR(tracker.faces()[0].y(), before.y(), 10);
    EXPECT_NEAR(tracker.faces()[0].width(), before.width(), 10);
}

TEST(FaceTrackerTest, FindsMoreFacesLater) {
    auto state = std::make_shared<FakeFinder::State>();
    FaceTracker tracker(std::make_unique<FakeFinder>(state), 0);
    const GrayImage image = FlatImage(320, 240);
    state->faces = {{.x = 80, .y = 100, .eyes = 20, .confidence = 0.52}};
    int64_t now = kSecond;
    for (int i = 0; i < 3; ++i) tracker.Update(image, {0, 0, 320, 240}, now += kLook);
    state->faces.push_back({.x = 220, .y = 100, .eyes = 20, .confidence = 0.54});
    for (int i = 0; i < 20; ++i) tracker.Update(image, {0, 0, 320, 240}, now += kLook);
    const auto faces = tracker.faces();
    ASSERT_EQ(faces.size(), 2u);
    // The surest first.
    EXPECT_NEAR(faces[0].x(), 220, 1);
    EXPECT_GT(faces[0].score, faces[1].score);

    // No more than that.
    state->faces.clear();
    for (int i = 0; i < 15; ++i) {
        const double x = 30.0 + 60 * (i % 5);
        const double y = 30.0 + 80 * (i / 5);
        state->faces.push_back({.x = x, .y = y, .eyes = 16, .confidence = 0.52});
    }
    for (int i = 0; i < 40; ++i) tracker.Update(image, {0, 0, 320, 240}, now += kLook);
    EXPECT_EQ(tracker.faces().size(), FaceTracker::kMaxFaces);
}

TEST(FaceDetectorTest, FindsFacesInFrames) {
    // The view is a part of the frame that shows half of a sensor.
    GrayImage image = FlatImage(1600, 1000);
    DrawFace(900, 500, 100, 0, &image);
    const I420Image frame = ToFrame(image);
    const Rect view = {400, 200, 960, 720};
    const Rect field = {1000, 750, 2000, 1500};
    FaceDetector detector(0);
    int64_t now = 100 * kSecond;
    EXPECT_TRUE(detector.Faces(now).empty());
    ASSERT_TRUE(detector.Submit(frame, view, field, now));
    detector.Wait();
    // Not so soon again.
    EXPECT_FALSE(detector.Submit(frame, view, field, now + kLook / 2));
    ASSERT_TRUE(detector.Submit(frame, view, field, now += kLook));
    detector.Wait();
    const auto faces = detector.Faces(now);
    ASSERT_EQ(faces.size(), 1u);
    const double scale = 2000.0 / 960;
    EXPECT_NEAR(faces[0].x(), 1000 + 500 * scale, 40);
    EXPECT_NEAR(faces[0].y(), 750 + (300 + 35) * scale, 40);
    EXPECT_NEAR(faces[0].width(), 230 * scale, 60);
    // Without new frames they expire.
    EXPECT_TRUE(detector.Faces(now + 2 * kSecond).empty());

    EXPECT_FALSE(detector.Submit(frame, {800, 200, 960, 720}, field, now + 5 * kSecond));
    EXPECT_FALSE(detector.Submit(frame, {}, field, now + 5 * kSecond));
}

TEST(FaceRectangleTest, MapsToTheCrop) {
    const Face face = {1500, 1000, 1700, 1300, 80};
    // Without zoom, with a crop region, and with a zoom ratio of 2.
    EXPECT_EQ(FaceRectangle(face, {0, 0, 4000, 3000}, {0, 0, 4000, 3000}),
              (Rect{1500, 1000, 200, 300}));
    EXPECT_EQ(FaceRectangle(face, {1000, 750, 2000, 1500}, {1000, 750, 2000, 1500}),
              (Rect{1500, 1000, 200, 300}));
    EXPECT_EQ(FaceRectangle(face, {1000, 750, 2000, 1500}, {0, 0, 4000, 3000}),
              (Rect{1000, 500, 400, 600}));
    // A wide angle lens shows more than the array.
    EXPECT_EQ(FaceRectangle(face, {-1000, -750, 6000, 4500}, {0, 0, 4000, 3000}),
              (Rect{1667, 1167, 133, 200}));
    // Clamped at the edge, dropped beyond.
    EXPECT_EQ(FaceRectangle(face, {1550, 750, 2000, 1500}, {0, 0, 2000, 1500}),
              (Rect{0, 250, 150, 300}));
    EXPECT_EQ(FaceRectangle(face, {1650, 750, 2000, 1500}, {0, 0, 2000, 1500}), std::nullopt);
    EXPECT_EQ(FaceRectangle(face, {}, {0, 0, 2000, 1500}), std::nullopt);
}

TEST(PriorityFaceTest, StaysUntilItMoves) {
    PriorityFace priority;
    EXPECT_FALSE(priority.Update({}).has_value());
    ASSERT_TRUE(priority.Update({At(500, 500, 100), At(1000, 500, 200)}).has_value());
    EXPECT_EQ(priority.Update({At(1000, 500, 200)})->x(), 1000);
    // Jitter does not count.
    EXPECT_EQ(priority.Update({At(1030, 510, 220)})->x(), 1000);
    EXPECT_EQ(priority.Update({At(1100, 510, 200)})->x(), 1100);
    // One that is hardly larger does not take over, a much larger one does.
    EXPECT_EQ(priority.Update({At(400, 500, 220), At(1100, 510, 200)})->x(), 1100);
    EXPECT_EQ(priority.Update({At(400, 500, 300), At(1100, 510, 200)})->x(), 400);
    EXPECT_FALSE(priority.Update({}).has_value());
}

}  // namespace
}  // namespace aidl::android::hardware::camera::mainline
