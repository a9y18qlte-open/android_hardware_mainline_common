/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

#include "convert/Image.h"
#include "face/FaceTracker.h"

namespace aidl::android::hardware::camera::mainline {

// Looks for faces in the frames of a camera, on a thread of its own with a low
// priority. Takes no time while it gets no frames.
class FaceDetector {
  public:
    // See FaceTracker.
    explicit FaceDetector(int32_t orientation,
                          std::unique_ptr<FaceFinder> finder =
                                  FaceFinder::Create(FaceTracker::kMaxSide));
    ~FaceDetector();

    // Takes a small copy of the part `view` of a frame, which shows the rectangle
    // `field` of the scene, if it is time to look for faces again and the thread is
    // done with the last one. Returns whether it did.
    bool Submit(const I420Image& frame, const Rect& view, const Rect& field, int64_t now_ns);

    // The faces found last, the surest first, in the coordinates of `field`; none if
    // that was long ago.
    std::vector<Face> Faces(int64_t now_ns);

    // For the unit tests: waits until the thread is done with the last frame.
    void Wait();

  private:
    void Run();

    FaceTracker tracker_;
    std::mutex lock_;
    std::condition_variable changed_;
    bool stopping_ = false;
    // The thread works on image_ and field_.
    bool busy_ = false;
    GrayImage image_;
    Rect field_;
    int64_t submitted_ns_ = 0;
    int64_t next_ns_ = 0;
    std::vector<Face> faces_;
    std::thread thread_;
};

// The rectangle of a face as a result has to report it, when the output shows
// `field` of the scene and results call that `crop`: clamped to `crop`, nothing if
// the middle of the face is outside.
std::optional<Rect> FaceRectangle(const Face& face, const Rect& field, const Rect& crop);

}  // namespace aidl::android::hardware::camera::mainline
