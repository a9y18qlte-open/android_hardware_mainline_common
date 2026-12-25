/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#include "stab/Stabilizer.h"

#include <algorithm>
#include <array>
#include <cmath>

namespace aidl::android::hardware::camera::mainline {

namespace {

// How fast the smooth camera follows the real one (1/s): when the two look in
// the same direction, and at the end of the margin.
constexpr double kFollowSlow = 0.6;
constexpr double kFollowFast = 10.0;

// A turn that goes on: time that is averaged, the speed (rad/s) from which on it
// is one, and how even it has to be (1: always the same direction).
constexpr double kTurnTime = 0.5;
constexpr double kTurnSpeed[] = {0.03, 0.12};
constexpr double kTurnEvenness[] = {0.5, 0.85};

// Frames further apart than this have nothing to do with each other.
constexpr double kMaxStep = 0.5;

// Orientations that are looked up per frame; those of the rows in between are
// interpolated.
constexpr int kRowSteps = 32;
constexpr int kAverageSteps = 4;

double SmoothStep(double from, double to, double value) {
    const double x = std::clamp((value - from) / (to - from), 0.0, 1.0);
    return x * x * (3 - 2 * x);
}

// When the row at that height of the image was exposed.
int64_t RowTime(const StabilizerFrame& frame, double y) {
    const double left = 1.0 - y / std::max(frame.size.height, 1);
    return frame.read_out_ns - frame.exposure_time_ns / 2 -
           static_cast<int64_t>(left * frame.readout_time_ns);
}

int64_t MiddleTime(const StabilizerFrame& frame) {
    return RowTime(frame, frame.shown.y + frame.shown.height / 2.0);
}

// How far the camera can turn about its axes before the edge of the image shows.
std::array<double, 3> Limits(const StabilizerFrame& frame) {
    const Rect& shown = frame.shown;
    const double x = std::min(shown.x, frame.size.width - shown.x - shown.width);
    const double y = std::min(shown.y, frame.size.height - shown.y - shown.height);
    const auto angle = [](double margin, double distance) {
        return std::max(margin, 1.0) / std::max(distance, 1.0);
    };
    return {angle(y, frame.focal), angle(x, frame.focal),
            std::min(angle(y, shown.width / 2.0), angle(x, shown.height / 2.0))};
}

double Share(const Vector3& offset, const std::array<double, 3>& limits) {
    return std::max({std::abs(offset.x) / limits[0], std::abs(offset.y) / limits[1],
                     std::abs(offset.z) / limits[2]});
}

WarpMesh::Point PlainPoint(const Size& size, const Rect& shown, int column, int row) {
    return {static_cast<float>((shown.x + static_cast<double>(shown.width) * column /
                                                  WarpMesh::kColumns) / size.width),
            static_cast<float>((shown.y + static_cast<double>(shown.height) * row /
                                                  WarpMesh::kRows) / size.height)};
}

// Projects points of the smooth camera's image into the one of the real camera.
class Projection {
  public:
    Projection(const std::vector<Rotation>& rows, const Rotation& smooth,
               const StabilizerFrame& frame)
        : frame_(frame) {
        turns_.reserve(rows.size());
        for (const Rotation& row : rows) turns_.push_back(row.Inverse() * smooth);
    }

    WarpMesh::Point operator()(const Rect& shown, int column, int row) const {
        const double y = shown.y + static_cast<double>(shown.height) * row / WarpMesh::kRows;
        const Vector3 ray = {
                (shown.x + static_cast<double>(shown.width) * column / WarpMesh::kColumns -
                 frame_.center_x) / frame_.focal,
                (y - frame_.center_y) / frame_.focal, 1.0};
        // Which row shows the point depends on when that was read out.
        double image_x = 0.0;
        double image_y = y;
        for (int i = 0; i < 3; ++i) {
            const double position =
                    std::clamp(image_y / frame_.size.height, 0.0, 1.0) * (turns_.size() - 1);
            const size_t above = std::min(static_cast<size_t>(position), turns_.size() - 2);
            const double share = position - above;
            const auto [x0, y0] = Project(turns_[above], ray);
            const auto [x1, y1] = Project(turns_[above + 1], ray);
            image_x = x0 + (x1 - x0) * share;
            image_y = y0 + (y1 - y0) * share;
        }
        return {static_cast<float>(image_x / frame_.size.width),
                static_cast<float>(image_y / frame_.size.height)};
    }

    // Whether all of the output is within the image.
    bool Fits() const {
        const auto inside = [&](int column, int row) {
            const auto [x, y] = (*this)(frame_.shown, column, row);
            return x >= 0.0f && x <= 1.0f && y >= 0.0f && y <= 1.0f;
        };
        for (int row = 0; row <= WarpMesh::kRows; ++row) {
            if (!inside(0, row) || !inside(WarpMesh::kColumns, row)) return false;
        }
        for (int column = 1; column < WarpMesh::kColumns; ++column) {
            if (!inside(column, 0) || !inside(column, WarpMesh::kRows)) return false;
        }
        return true;
    }

  private:
    std::array<double, 2> Project(const Rotation& turn, const Vector3& ray) const {
        const Vector3 seen = turn.Apply(ray);
        const double depth = std::max(seen.z, 0.1);
        return {frame_.center_x + frame_.focal * seen.x / depth,
                frame_.center_y + frame_.focal * seen.y / depth};
    }

    const StabilizerFrame& frame_;
    std::vector<Rotation> turns_;
};

template <typename Position>
WarpMesh MakeMesh(const Position& position) {
    WarpMesh mesh;
    mesh.points.reserve((WarpMesh::kColumns + 1) * (WarpMesh::kRows + 1));
    for (int row = 0; row <= WarpMesh::kRows; ++row) {
        for (int column = 0; column <= WarpMesh::kColumns; ++column) {
            const WarpMesh::Point point = position(column, row);
            mesh.points.push_back(
                    {std::clamp(point.x, 0.0f, 1.0f), std::clamp(point.y, 0.0f, 1.0f)});
        }
    }
    return mesh;
}

}  // namespace

Stabilizer::Stabilizer(int32_t orientation, bool front) {
    // Images that are upright on the device: right, down and forward are x, -y
    // and -z of the device for a camera at the back, -x, -y and z at the front.
    const Rotation upright = front ? Rotation{0, 0, 0, 1} : Rotation{0, 1, 0, 0};
    mounting_ = upright * Rotation::FromVector({0, 0, orientation * M_PI / 180});
}

void Stabilizer::Reset() {
    state_.reset();
    correction_ = {};
}

int64_t Stabilizer::NeededUntil(const StabilizerFrame& frame) {
    return std::max(RowTime(frame, frame.size.height), MiddleTime(frame) + kLookAheadNs);
}

Rotation Stabilizer::CameraAt(const GyroTrack& track, int64_t time_ns) const {
    return track.At(time_ns) * mounting_;
}

void Stabilizer::Follow(const GyroTrack& track, const StabilizerFrame& frame, int64_t time_ns) {
    const Rotation now = CameraAt(track, time_ns);
    const Rotation ahead = CameraAt(track, time_ns + kLookAheadNs);

    // Without the fast shaking around that time.
    Vector3 sum;
    double weights = 0.0;
    for (int i = -kAverageSteps; i <= kAverageSteps; ++i) {
        const double distance = static_cast<double>(i) / kAverageSteps;
        const double weight = std::exp(-2 * distance * distance);
        const Rotation other =
                CameraAt(track, time_ns + static_cast<int64_t>(distance * kLookAheadNs));
        sum = sum + (now.Inverse() * other).ToVector() * weight;
        weights += weight;
    }
    const Rotation target = now * Rotation::FromVector(sum * (1 / weights));

    const double step = state_.has_value() ? (time_ns - state_->time_ns) * 1e-9 : 0.0;
    if (step <= 0.0 || step > kMaxStep) {
        state_ = State{.time_ns = time_ns, .orientation = target};
        return;
    }
    State& state = *state_;

    const Rotation before = CameraAt(track, state.time_ns + kLookAheadNs);
    const Vector3 rate = (before.Inverse() * ahead).ToVector() * (1 / step);
    const double share = 1 - std::exp(-step / kTurnTime);
    state.mean_rate = state.mean_rate + (rate - state.mean_rate) * share;
    state.mean_speed += (rate.Length() - state.mean_speed) * share;
    const double speed = state.mean_rate.Length();
    const double turning =
            SmoothStep(kTurnSpeed[0], kTurnSpeed[1], speed) *
            SmoothStep(kTurnEvenness[0], kTurnEvenness[1], speed / (state.mean_speed + 1e-6));
    const Vector3 turn = state.mean_rate * turning;

    // Critically damped, relative to the turn.
    const auto limits = Limits(frame);
    const Rotation expected = state.orientation * Rotation::FromVector(turn * step);
    const double used = std::max(Share((now.Inverse() * expected).ToVector(), limits),
                                 Share((ahead.Inverse() * expected).ToVector(), limits));
    const double follow = kFollowSlow + (kFollowFast - kFollowSlow) * SmoothStep(0.0, 1.0, used);
    const double decay = std::exp(-follow * step);
    const Vector3 offset = (target.Inverse() * expected).ToVector();
    const Vector3 speed_left = state.rate - turn;
    const Vector3 change = (speed_left + offset * follow) * step;
    state.orientation =
            (target * Rotation::FromVector((offset + change) * decay)).Normalized();
    state.rate = turn + (speed_left - change * follow) * decay;
    state.time_ns = time_ns;
}

std::vector<WarpMesh> Stabilizer::Warp(const GyroTrack& track, const StabilizerFrame& frame,
                                       const std::vector<Rect>& parts) {
    std::vector<WarpMesh> meshes;
    const int64_t time_ns = MiddleTime(frame);
    if (frame.focal <= 0.0 ||
        !track.Covers(std::min(RowTime(frame, 0), time_ns - kLookAheadNs), NeededUntil(frame))) {
        Reset();
        for (const Rect& part : parts) {
            meshes.push_back(MakeMesh([&](int column, int row) {
                return PlainPoint(frame.size, part, column, row);
            }));
        }
        return meshes;
    }

    const std::optional<State> last = state_;
    Follow(track, frame, time_ns);

    std::vector<Rotation> rows;
    for (int i = 0; i <= kRowSteps; ++i) {
        rows.push_back(CameraAt(
                track, RowTime(frame, static_cast<double>(frame.size.height) * i / kRowSteps)));
    }
    const Rotation now = CameraAt(track, time_ns);
    if (!Projection(rows, state_->orientation, frame).Fits()) {
        // As far as the image goes.
        double inside = 0.0;
        double outside = 1.0;
        for (int i = 0; i < 8; ++i) {
            const double share = (inside + outside) / 2;
            const bool fits =
                    Projection(rows, now.Towards(state_->orientation, share), frame).Fits();
            (fits ? inside : outside) = share;
        }
        state_->orientation = now.Towards(state_->orientation, inside);
        if (last.has_value() && time_ns > last->time_ns) {
            state_->rate = (last->orientation.Inverse() * state_->orientation).ToVector() *
                           (1e9 / (time_ns - last->time_ns));
        }
    }
    correction_ = (now.Inverse() * state_->orientation).ToVector();
    const Projection project(rows, state_->orientation, frame);
    for (const Rect& part : parts) {
        meshes.push_back(
                MakeMesh([&](int column, int row) { return project(part, column, row); }));
    }
    return meshes;
}

}  // namespace aidl::android::hardware::camera::mainline
