/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "MainlineCamera_Gyro"

#include "stab/GyroSource.h"

#include <unistd.h>

#include <algorithm>
#include <string>

#include <aidl/android/frameworks/sensorservice/BnEventQueueCallback.h>
#include <aidl/android/frameworks/sensorservice/ISensorManager.h>
#include <android-base/logging.h>
#include <android/binder_manager.h>

namespace aidl::android::hardware::camera::mainline {

namespace {

using ::aidl::android::frameworks::sensorservice::BnEventQueueCallback;
using ::aidl::android::frameworks::sensorservice::IEventQueue;
using ::aidl::android::frameworks::sensorservice::ISensorManager;
using ::aidl::android::hardware::sensors::Event;
using ::aidl::android::hardware::sensors::SensorInfo;
using ::aidl::android::hardware::sensors::SensorType;

// 200 Hz, the most that everybody may have.
constexpr int32_t kPeriodUs = 5000;

constexpr const char* kFeatureFiles[] = {
        "/vendor/etc/permissions/android.hardware.sensor.gyroscope.xml",
        "/odm/etc/permissions/android.hardware.sensor.gyroscope.xml",
};

std::shared_ptr<ISensorManager> SensorManager() {
    const std::string name = std::string(ISensorManager::descriptor) + "/default";
    return ISensorManager::fromBinder(
            ::ndk::SpAIBinder(AServiceManager_checkService(name.c_str())));
}

class Callback : public BnEventQueueCallback {
  public:
    explicit Callback(std::shared_ptr<GyroTrack> track) : track_(std::move(track)) {}

    ::ndk::ScopedAStatus onEvent(const Event& event) override {
        if (event.payload.getTag() == Event::EventPayload::vec3) {
            const auto& rate = event.payload.get<Event::EventPayload::vec3>();
            track_->Add(event.timestamp, {rate.x, rate.y, rate.z});
        }
        return ::ndk::ScopedAStatus::ok();
    }

  private:
    const std::shared_ptr<GyroTrack> track_;
};

class SensorServiceGyro : public GyroSource {
  public:
    SensorServiceGyro(std::shared_ptr<IEventQueue> queue, int32_t handle)
        : queue_(std::move(queue)), handle_(handle) {}
    ~SensorServiceGyro() override { queue_->disableSensor(handle_); }

  private:
    const std::shared_ptr<IEventQueue> queue_;
    const int32_t handle_;
};

}  // namespace

bool GyroSource::HasGyroscope() {
    if (const auto manager = SensorManager(); manager != nullptr) {
        SensorInfo sensor;
        return manager->getDefaultSensor(SensorType::GYROSCOPE, &sensor).isOk();
    }
    return std::any_of(std::begin(kFeatureFiles), std::end(kFeatureFiles),
                       [](const char* path) { return access(path, F_OK) == 0; });
}

std::unique_ptr<GyroSource> GyroSource::Start(std::shared_ptr<GyroTrack> track) {
    const auto manager = SensorManager();
    if (manager == nullptr) {
        LOG(ERROR) << "no sensor service";
        return nullptr;
    }
    SensorInfo sensor;
    auto status = manager->getDefaultSensor(SensorType::GYROSCOPE, &sensor);
    if (!status.isOk()) {
        LOG(ERROR) << "no gyroscope: " << status.getDescription();
        return nullptr;
    }
    std::shared_ptr<IEventQueue> queue;
    status = manager->createEventQueue(::ndk::SharedRefBase::make<Callback>(std::move(track)),
                                       &queue);
    if (status.isOk() && queue != nullptr) {
        status = queue->enableSensor(sensor.sensorHandle, std::max(kPeriodUs, sensor.minDelayUs),
                                     /*maxBatchReportLatencyUs=*/0);
        if (status.isOk()) {
            return std::make_unique<SensorServiceGyro>(std::move(queue), sensor.sensorHandle);
        }
    }
    LOG(ERROR) << sensor.name << " does not start: " << status.getDescription();
    return nullptr;
}

}  // namespace aidl::android::hardware::camera::mainline
