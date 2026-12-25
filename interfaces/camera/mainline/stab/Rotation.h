/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <algorithm>
#include <cmath>

namespace aidl::android::hardware::camera::mainline {

struct Vector3 {
    double x = 0.0;
    double y = 0.0;
    double z = 0.0;

    Vector3 operator+(const Vector3& o) const { return {x + o.x, y + o.y, z + o.z}; }
    Vector3 operator-(const Vector3& o) const { return {x - o.x, y - o.y, z - o.z}; }
    Vector3 operator*(double s) const { return {x * s, y * s, z * s}; }
    double Length() const { return std::sqrt(x * x + y * y + z * z); }
};

// A rotation as a unit quaternion. a * b rotates by b first.
struct Rotation {
    double w = 1.0;
    double x = 0.0;
    double y = 0.0;
    double z = 0.0;

    // By the length of the vector (radians) about its direction.
    static Rotation FromVector(const Vector3& v) {
        const double angle = v.Length();
        const double s = angle < 1e-9 ? 0.5 : std::sin(angle / 2) / angle;
        return Rotation{std::cos(angle / 2), v.x * s, v.y * s, v.z * s};
    }

    // The inverse of FromVector(), for the shorter way round.
    Vector3 ToVector() const {
        const double sign = w < 0 ? -1.0 : 1.0;
        const double length = std::sqrt(x * x + y * y + z * z);
        const double angle = 2 * std::atan2(length, w * sign);
        const double s = sign * (length < 1e-9 ? 2.0 : angle / length);
        return {x * s, y * s, z * s};
    }

    Rotation operator*(const Rotation& o) const {
        return {w * o.w - x * o.x - y * o.y - z * o.z, w * o.x + x * o.w + y * o.z - z * o.y,
                w * o.y - x * o.z + y * o.w + z * o.x, w * o.z + x * o.y - y * o.x + z * o.w};
    }

    Rotation Inverse() const { return {w, -x, -y, -z}; }

    Rotation Normalized() const {
        const double length = std::sqrt(w * w + x * x + y * y + z * z);
        return {w / length, x / length, y / length, z / length};
    }

    Vector3 Apply(const Vector3& v) const {
        const Vector3 t = {2 * (y * v.z - z * v.y), 2 * (z * v.x - x * v.z),
                           2 * (x * v.y - y * v.x)};
        return {v.x + w * t.x + y * t.z - z * t.y, v.y + w * t.y + z * t.x - x * t.z,
                v.z + w * t.z + x * t.y - y * t.x};
    }

    // From this one (0) to `other` (1).
    Rotation Towards(const Rotation& other, double share) const {
        return (*this * FromVector((Inverse() * other).ToVector() * share)).Normalized();
    }
};

}  // namespace aidl::android::hardware::camera::mainline
