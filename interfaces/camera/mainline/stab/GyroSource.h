/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <memory>

#include "stab/GyroTrack.h"

namespace aidl::android::hardware::camera::mainline {

// Feeds a track from the gyroscope of the device for as long as it exists.
class GyroSource {
  public:
    virtual ~GyroSource() = default;

    // Whether the device has a gyroscope. Asks the sensor service, or, as long as
    // that has not started yet, the feature files of the device.
    static bool HasGyroscope();
    // Starts the gyroscope through the sensor service. Returns nullptr on failure.
    static std::unique_ptr<GyroSource> Start(std::shared_ptr<GyroTrack> track);
};

}  // namespace aidl::android::hardware::camera::mainline
