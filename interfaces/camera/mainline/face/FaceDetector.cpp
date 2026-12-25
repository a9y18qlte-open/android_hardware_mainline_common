/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "MainlineCamera_FaceDetector"

#include "face/FaceDetector.h"

#include <pthread.h>
#include <sys/resource.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <utility>

#include <android-base/logging.h>
#include <libyuv/scale.h>

namespace aidl::android::hardware::camera::mainline {

namespace {

// Of the thread: everything else goes first.
constexpr int kNice = 10;
// Faces are gone that long after the last frame it got.
constexpr int64_t kMaxAgeNs = 1'000'000'000;

// Sides are even, as the finder wants it, also of the turned image.
Size SmallSize(const Rect& view) {
    const double scale = std::min(1.0, static_cast<double>(FaceTracker::kMaxSide) /
                                               std::max(view.width, view.height));
    const auto side = [&](int32_t value) {
        return std::max(static_cast<int32_t>(value * scale) / 2 * 2, 2);
    };
    return {side(view.width), side(view.height)};
}

}  // namespace

FaceDetector::FaceDetector(int32_t orientation, std::unique_ptr<FaceFinder> finder)
    : tracker_(std::move(finder), orientation) {
    thread_ = std::thread(&FaceDetector::Run, this);
}

FaceDetector::~FaceDetector() {
    {
        std::lock_guard<std::mutex> lock(lock_);
        stopping_ = true;
    }
    changed_.notify_all();
    thread_.join();
}

bool FaceDetector::Submit(const I420Image& frame, const Rect& view, const Rect& field,
                          int64_t now_ns) {
    if (view.width < 2 || view.height < 2 || view.x < 0 || view.y < 0 ||
        view.x + view.width > frame.width() || view.y + view.height > frame.height()) {
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(lock_);
        if (busy_ || now_ns < next_ns_) return false;
    }
    // The thread does not touch these while it waits.
    image_.size = SmallSize(view);
    image_.data.resize(static_cast<size_t>(image_.size.width) * image_.size.height);
    libyuv::ScalePlane(frame.y() + static_cast<ptrdiff_t>(view.y) * frame.y_stride() + view.x,
                       frame.y_stride(), view.width, view.height, image_.data.data(),
                       image_.size.width, image_.size.width, image_.size.height,
                       libyuv::kFilterBilinear);
    field_ = field;
    {
        std::lock_guard<std::mutex> lock(lock_);
        submitted_ns_ = now_ns;
        busy_ = true;
    }
    changed_.notify_all();
    return true;
}

std::vector<Face> FaceDetector::Faces(int64_t now_ns) {
    std::lock_guard<std::mutex> lock(lock_);
    return now_ns - submitted_ns_ < kMaxAgeNs ? faces_ : std::vector<Face>{};
}

void FaceDetector::Wait() {
    std::unique_lock<std::mutex> lock(lock_);
    changed_.wait(lock, [&] { return !busy_; });
}

void FaceDetector::Run() {
    pthread_setname_np(pthread_self(), "faces");
    if (setpriority(PRIO_PROCESS, gettid(), kNice) != 0) PLOG(WARNING) << "setpriority";
    std::unique_lock<std::mutex> lock(lock_);
    while (true) {
        changed_.wait(lock, [&] { return stopping_ || busy_; });
        if (stopping_) return;
        const int64_t now_ns = submitted_ns_;
        lock.unlock();
        tracker_.Update(image_, field_, now_ns);
        std::vector<Face> faces = tracker_.faces();
        lock.lock();
        if (faces.size() != faces_.size()) LOG(DEBUG) << faces.size() << " face(s)";
        faces_ = std::move(faces);
        next_ns_ = tracker_.next_ns();
        busy_ = false;
        changed_.notify_all();
    }
}

std::optional<Rect> FaceRectangle(const Face& face, const Rect& field, const Rect& crop) {
    if (field.width <= 0 || field.height <= 0) return std::nullopt;
    const auto x = [&](double value) {
        return crop.x + (value - field.x) / field.width * crop.width;
    };
    const auto y = [&](double value) {
        return crop.y + (value - field.y) / field.height * crop.height;
    };
    if (x(face.x()) < crop.x || x(face.x()) >= crop.x + crop.width || y(face.y()) < crop.y ||
        y(face.y()) >= crop.y + crop.height) {
        return std::nullopt;
    }
    const auto clamped = [](double value, int32_t first, int32_t size) {
        return std::clamp(static_cast<int32_t>(std::lround(value)), first, first + size);
    };
    const int32_t left = clamped(x(face.left), crop.x, crop.width);
    const int32_t top = clamped(y(face.top), crop.y, crop.height);
    const int32_t right = clamped(x(face.right), crop.x, crop.width);
    const int32_t bottom = clamped(y(face.bottom), crop.y, crop.height);
    if (right <= left || bottom <= top) return std::nullopt;
    return Rect{left, top, right - left, bottom - top};
}

}  // namespace aidl::android::hardware::camera::mainline
