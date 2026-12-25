/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#include "face/FaceTracker.h"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <utility>

#include <libyuv/rotate.h>

namespace aidl::android::hardware::camera::mainline {

namespace {

// Quarters to turn the image by next to the last rotation that had a face, while
// there is none: mostly that one, then the device on either side, then upside down.
constexpr int kTurns[] = {0, 1, 0, 3, 0, 1, 0, 3, 0, 2};

// Time between two looks at known faces, and between two searches in all of the
// image: with faces, without any, and for some time after the first image.
constexpr int64_t kFollowNs = 100'000'000;
constexpr int64_t kSearchWithFacesNs = 1'500'000'000;
constexpr int64_t kSearchNs = 1'000'000'000;
constexpr int64_t kFirstSearchNs = 300'000'000;
constexpr int64_t kFirstNs = 3'000'000'000;
// After a longer pause it starts anew.
constexpr int64_t kPauseNs = 2'000'000'000;

// Smallest distance between the eyes, as a share of the longer side of the image.
// Every so many searches also look for the smaller ones, which takes longer.
constexpr double kMinEyes = 1.0 / 20;
constexpr double kMinSmallEyes = 1.0 / 29;
constexpr uint32_t kSmallEvery = 4;
constexpr double kMaxEyes = 1.0 / 2;

// Where the known face is looked for: so many distances between the eyes around the
// middle between them, for eyes as far apart as before times or divided by the last.
constexpr double kWindow = 2.6;
constexpr double kWindowScale = 1.3;

// How far a face extends from there.
constexpr double kSide = 1.15;
constexpr double kUp = 1.05;
constexpr double kDown = 1.75;

// A face has to be seen twice, and is gone when it was not for that many looks.
constexpr int kMinHits = 2;
constexpr int kMaxMisses = 4;
// The same face moves by less than that, as a share of its width, and takes this
// share of the new position while it hardly moves.
constexpr double kSameFace = 0.6;
constexpr double kStill = 0.12;
constexpr double kNewShare = 0.4;

double Distance(const Face& a, const Face& b) {
    return std::hypot(a.x() - b.x(), a.y() - b.y()) /
           std::max({a.width(), b.width(), 1e-6});
}

void Move(const Face& to, Face* face) {
    const bool still = Distance(to, *face) < kStill &&
                       std::abs(to.width() - face->width()) < 2 * kStill * face->width();
    const double share = still ? kNewShare : 1.0;
    const auto blend = [&](double from, double value) { return from + (value - from) * share; };
    face->left = blend(face->left, to.left);
    face->top = blend(face->top, to.top);
    face->right = blend(face->right, to.right);
    face->bottom = blend(face->bottom, to.bottom);
    face->score = to.score;
}

// A point of an image turned clockwise by so many quarters, in the image itself;
// both as shares of its size.
std::pair<double, double> TurnBack(double x, double y, int quarters) {
    switch (quarters) {
        case 1:
            return {y, 1.0 - x};
        case 2:
            return {1.0 - x, 1.0 - y};
        case 3:
            return {1.0 - y, x};
        default:
            return {x, y};
    }
}

}  // namespace

FaceTracker::FaceTracker(std::unique_ptr<FaceFinder> finder, int32_t orientation)
    : finder_(std::move(finder)), rotation_((orientation / 90 % 4 + 4) % 4) {}

std::vector<Face> FaceTracker::faces() const {
    std::vector<Face> faces;
    for (const Track& track : tracks_) {
        if (track.hits >= kMinHits) faces.push_back(track.face);
    }
    std::stable_sort(faces.begin(), faces.end(),
                     [](const Face& a, const Face& b) { return a.score > b.score; });
    return faces;
}

void FaceTracker::Turn(const GrayImage& image) {
    const Size size = image.size;
    turned_.size = current_ % 2 == 0 ? size : Size{size.height, size.width};
    turned_.data.resize(image.data.size());
    libyuv::RotatePlane(image.data.data(), size.width, turned_.data.data(), turned_.size.width,
                        size.width, size.height, static_cast<libyuv::RotationMode>(current_ * 90));
}

std::vector<Face> FaceTracker::Find(const Rect& window, double min_eyes, double max_eyes,
                                    const Rect& field) {
    const auto found = finder_->Find(turned_, window, static_cast<int>(std::floor(min_eyes)),
                                     static_cast<int>(std::ceil(max_eyes)));
    std::vector<Face> faces;
    for (const FoundFace& face : found) {
        const auto point = [&](double x, double y) {
            const auto [u, v] =
                    TurnBack(x / turned_.size.width, y / turned_.size.height, current_);
            return std::pair(field.x + u * field.width, field.y + v * field.height);
        };
        const auto [x0, y0] = point(face.x - kSide * face.eyes, face.y - kUp * face.eyes);
        const auto [x1, y1] = point(face.x + kSide * face.eyes, face.y + kDown * face.eyes);
        faces.push_back({.left = std::min(x0, x1),
                         .top = std::min(y0, y1),
                         .right = std::max(x0, x1),
                         .bottom = std::max(y0, y1),
                         .score = std::clamp(
                                 static_cast<int>(std::lround(50 + (face.confidence - 0.5) * 1000)),
                                 1, 100)});
    }
    std::stable_sort(faces.begin(), faces.end(),
                     [](const Face& a, const Face& b) { return a.score > b.score; });
    return faces;
}

void FaceTracker::Search(const Rect& field, int64_t now_ns) {
    const Size size = turned_.size;
    const double side = std::max(size.width, size.height);
    const bool small = searches_++ % kSmallEvery == 0;
    const auto found = Find({0, 0, size.width, size.height},
                            side * (small ? kMinSmallEyes : kMinEyes), side * kMaxEyes, field);
    searched_ns_ = now_ns;
    std::vector<bool> seen(tracks_.size(), false);
    for (const Face& face : found) {
        const auto track = std::find_if(tracks_.begin(), tracks_.end(), [&](const Track& known) {
            return Distance(known.face, face) < kSameFace;
        });
        if (track == tracks_.end()) {
            if (tracks_.size() < kMaxFaces) tracks_.push_back({.face = face});
            continue;
        }
        const size_t index = track - tracks_.begin();
        if (index >= seen.size() || seen[index]) continue;
        seen[index] = true;
        Move(face, &track->face);
        ++track->hits;
        track->misses = 0;
    }
    // Those it did not find may be too small for this one: Follow() decides.
}

void FaceTracker::Follow(const Rect& field) {
    const Size size = turned_.size;
    for (Track& track : tracks_) {
        // Back into the turned image; turning on by what is left of a full turn.
        const double u = (track.face.x() - field.x) / field.width;
        const double v = (track.face.y() - field.y) / field.height;
        const auto [x, y] = TurnBack(u, v, (4 - current_) % 4);
        const double across = current_ % 2 == 0 ? track.face.width() / field.width
                                                : track.face.height() / field.height;
        const double eyes = across * size.width / (2 * kSide);
        const double middle_y = y * size.height - (kDown - kUp) / 2 * eyes;
        const Rect window = {static_cast<int32_t>(x * size.width - kWindow * eyes),
                             static_cast<int32_t>(middle_y - kWindow * eyes),
                             static_cast<int32_t>(2 * kWindow * eyes),
                             static_cast<int32_t>(2 * kWindow * eyes)};
        const auto found = Find(window, eyes / kWindowScale, eyes * kWindowScale, field);
        const auto nearest = std::min_element(
                found.begin(), found.end(), [&](const Face& a, const Face& b) {
                    return Distance(a, track.face) < Distance(b, track.face);
                });
        if (nearest != found.end() && Distance(*nearest, track.face) < 2 * kSameFace) {
            Move(*nearest, &track.face);
            ++track.hits;
            track.misses = 0;
        } else {
            ++track.misses;
        }
    }
    std::vector<Track> left;
    for (const Track& track : tracks_) {
        if (track.misses >= (track.hits < kMinHits ? 1 : kMaxMisses)) continue;
        // Two may end up on one face.
        if (std::any_of(left.begin(), left.end(), [&](const Track& other) {
                return Distance(other.face, track.face) < kSameFace / 2;
            })) {
            continue;
        }
        left.push_back(track);
    }
    tracks_ = std::move(left);
}

void FaceTracker::Update(const GrayImage& image, const Rect& field, int64_t now_ns) {
    if (image.size.width <= 0 || image.size.height <= 0 || field.width <= 0 || field.height <= 0) {
        return;
    }
    if (started_ns_ == 0 || now_ns > next_ns_ + kPauseNs) {
        tracks_.clear();
        turn_ = 0;
        started_ns_ = now_ns;
        searched_ns_ = 0;
        searches_ = 0;
    }
    if (tracks_.empty()) {
        current_ = (rotation_ + kTurns[turn_++ % std::size(kTurns)]) % 4;
        Turn(image);
        Search(field, now_ns);
        if (!tracks_.empty()) turn_ = 0;
    } else {
        Turn(image);
        Follow(field);
        if (!tracks_.empty() && now_ns - searched_ns_ >= kSearchWithFacesNs) {
            Search(field, now_ns);
        }
        if (std::any_of(tracks_.begin(), tracks_.end(),
                        [](const Track& track) { return track.hits >= kMinHits; })) {
            rotation_ = current_;
        }
    }
    next_ns_ = now_ns + (!tracks_.empty()                       ? kFollowNs
                         : now_ns - started_ns_ < kFirstNs ? kFirstSearchNs
                                                                : kSearchNs);
}

}  // namespace aidl::android::hardware::camera::mainline
