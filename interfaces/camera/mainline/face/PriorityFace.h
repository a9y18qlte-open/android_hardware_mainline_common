/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <optional>
#include <vector>

#include "face/FaceTracker.h"

namespace aidl::android::hardware::camera::mainline {

// The face that exposure and focus go by: the largest one. It stays where it is
// until the face really moves, as autofocus starts anew when it does.
class PriorityFace {
  public:
    const std::optional<Face>& Update(const std::vector<Face>& faces);

  private:
    std::optional<Face> face_;
};

}  // namespace aidl::android::hardware::camera::mainline
