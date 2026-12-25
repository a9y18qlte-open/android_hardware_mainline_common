/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <cstdint>
#include <optional>
#include <vector>

#include "convert/Image.h"
#include "stab/GyroTrack.h"
#include "stab/Rotation.h"

namespace aidl::android::hardware::camera::mainline {

// Where a frame comes from.
struct StabilizerFrame {
    // Size of the image, whose rows are read out one after the other.
    Size size;
    // Focal length in pixels of the image.
    double focal = 0.0;
    // Optical centre in the image.
    double center_x = 0.0;
    double center_y = 0.0;
    // The part that is shown when nothing moves; of several, all of them.
    Rect shown;
    // When the last row was read out, and how long that took for all of them
    // (CLOCK_BOOTTIME).
    int64_t read_out_ns = 0;
    int64_t readout_time_ns = 0;
    int64_t exposure_time_ns = 0;
};

// Which part of an image to show where: a grid that spans the output evenly,
// with the position in the image (0-1) of each of its points, row by row.
struct WarpMesh {
    static constexpr int kColumns = 16;
    static constexpr int kRows = 24;
    struct Point {
        float x = 0.0f;
        float y = 0.0f;
    };
    std::vector<Point> points;

    const Point& At(int column, int row) const { return points[row * (kColumns + 1) + column]; }
};

// Video stabilisation: finds the orientation of a camera that would have moved
// smoothly, and how the frames of the real one have to be bent to look like
// taken with it. Every row counts with the orientation it was exposed at, which
// also straightens what a rolling shutter skews.
//
// The smooth camera stays where it is as long as the device only shakes. The
// closer it gets to what the margin around the shown part allows, the faster
// it follows, and it goes along with turns that go on in one direction.
class Stabilizer {
  public:
    // Frames may be finished this much later than they were taken: what the
    // device does in that time is known then.
    static constexpr int64_t kLookAheadNs = 20'000'000;

    // `orientation`: clockwise angle by which images have to be turned to be
    // upright on the device (ANDROID_SENSOR_ORIENTATION), `front`: the camera
    // looks out of the display.
    Stabilizer(int32_t orientation, bool front);

    // The next frame starts with the orientation it has.
    void Reset();

    // The last time that has to be known to warp a frame.
    static int64_t NeededUntil(const StabilizerFrame& frame);

    // To be called for every frame in order: how to show `parts`, which are within
    // frame.shown. They stay plain parts of the image if the track does not cover
    // the time of the frame.
    std::vector<WarpMesh> Warp(const GyroTrack& track, const StabilizerFrame& frame,
                               const std::vector<Rect>& parts);
    WarpMesh Warp(const GyroTrack& track, const StabilizerFrame& frame) {
        return Warp(track, frame, std::vector<Rect>{frame.shown}).front();
    }

    // Of the last frame, for tests: how far the smooth camera is turned from the
    // real one, about the axes of the image (right, down, forward).
    Vector3 correction() const { return correction_; }

  private:
    // Orientation of the camera.
    Rotation CameraAt(const GyroTrack& track, int64_t time_ns) const;
    void Follow(const GyroTrack& track, const StabilizerFrame& frame, int64_t time_ns);

    // Turns the axes of the image into those of the device.
    Rotation mounting_;
    struct State {
        int64_t time_ns = 0;
        Rotation orientation;
        // About the axes of the smooth camera, in rad/s.
        Vector3 rate;
        // Slow averages of the rate of the real camera, and of its size: they
        // are the same in a turn, and differ when it only shakes.
        Vector3 mean_rate;
        double mean_speed = 0.0;
    };
    std::optional<State> state_;
    Vector3 correction_;
};

}  // namespace aidl::android::hardware::camera::mainline
