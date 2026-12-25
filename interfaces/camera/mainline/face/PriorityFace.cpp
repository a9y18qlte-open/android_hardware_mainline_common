/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#include "face/PriorityFace.h"

#include <algorithm>
#include <cmath>

namespace aidl::android::hardware::camera::mainline {

namespace {

// As shares of its width.
constexpr double kMaxMove = 0.3;
constexpr double kMaxGrowth = 0.3;
// Another face has to be that much larger to take over.
constexpr double kTakeOver = 1.25;

double Distance(const Face& a, const Face& b) {
    return std::hypot(a.x() - b.x(), a.y() - b.y()) / std::max(a.width(), 1.0);
}

}  // namespace

const std::optional<Face>& PriorityFace::Update(const std::vector<Face>& faces) {
    const auto largest =
            std::max_element(faces.begin(), faces.end(), [](const Face& a, const Face& b) {
                return a.width() < b.width();
            });
    if (largest == faces.end()) {
        face_.reset();
        return face_;
    }
    const Face* next = &*largest;
    if (face_.has_value()) {
        const auto same = std::min_element(faces.begin(), faces.end(),
                                           [&](const Face& a, const Face& b) {
                                               return Distance(*face_, a) < Distance(*face_, b);
                                           });
        if (Distance(*face_, *same) < 1.0 && largest->width() < kTakeOver * same->width()) {
            next = &*same;
        }
        if (Distance(*face_, *next) < kMaxMove &&
            std::abs(next->width() - face_->width()) < kMaxGrowth * face_->width()) {
            return face_;
        }
    }
    face_ = *next;
    return face_;
}

}  // namespace aidl::android::hardware::camera::mainline
