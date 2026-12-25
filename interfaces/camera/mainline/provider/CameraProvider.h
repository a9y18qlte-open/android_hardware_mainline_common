/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <array>
#include <chrono>
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <aidl/android/hardware/camera/provider/BnCameraProvider.h>

#include "Properties.h"
#include "device/CameraDevice.h"
#include "provider/CameraIdAllocator.h"
#include "provider/DeviceMonitor.h"
#include "provider/Discovery.h"
#include "provider/PipelineAllocator.h"

namespace aidl::android::hardware::camera::mainline {

class CameraProvider : public provider::BnCameraProvider {
  public:
    explicit CameraProvider(const Properties& properties);
    ~CameraProvider() override;

    // Scans for cameras and starts watching for hotplug.
    void Start();

    // Blocks until `count` internal cameras are present or `timeout` passed.
    // Returns whether they are.
    bool WaitForInternalCameras(int count, std::chrono::milliseconds timeout);

    // ICameraProvider
    ::ndk::ScopedAStatus setCallback(
            const std::shared_ptr<provider::ICameraProviderCallback>& callback) override;
    ::ndk::ScopedAStatus getVendorTags(
            std::vector<::aidl::android::hardware::camera::common::VendorTagSection>* tags)
            override;
    ::ndk::ScopedAStatus getCameraIdList(std::vector<std::string>* ids) override;
    ::ndk::ScopedAStatus getCameraDeviceInterface(
            const std::string& name, std::shared_ptr<device::ICameraDevice>* device) override;
    ::ndk::ScopedAStatus notifyDeviceStateChange(int64_t state) override;
    ::ndk::ScopedAStatus getConcurrentCameraIds(
            std::vector<provider::ConcurrentCameraIdCombination>* combinations) override;
    ::ndk::ScopedAStatus isConcurrentStreamCombinationSupported(
            const std::vector<provider::CameraIdAndStreamCombination>& configs,
            bool* supported) override;

  private:
    struct Camera {
        CameraCandidate candidate;
        int id = -1;
        // "device@1.1/internal/<id>"
        std::string name;
        std::shared_ptr<const CameraDescription> description;
        // Only exists as part of the logical multi-camera.
        bool hidden = false;
        // Handed out by getCameraDeviceInterface(), the same object every
        // time, so that it can keep track of its session.
        std::shared_ptr<CameraDevice> device;
    };

    // Makes the logical multi-camera once all of its lenses are there. Returns
    // the name of a new one, empty if there is none.
    std::string AddLogicalCameraLocked();
    void ResolveBokehLocked(const std::set<std::string>& added_keys);
    std::shared_ptr<CameraDevice> MakeDevice(const Camera& camera, std::shared_ptr<Flash> flash);
    // Whether only one of them can be open.
    static bool Conflict(const Camera& a, const Camera& b);
    CameraDevice::ResourceCost Cost(const std::string& name);
    // Pairs of internal cameras that can stream at the same time, by ID.
    std::vector<std::array<const Camera*, 2>> ConcurrentPairsLocked() const;

    // A status change to send to the framework.
    struct StatusChange {
        std::string name;
        ::aidl::android::hardware::camera::common::CameraDeviceStatus status;
    };

    // Runs discovery and updates the camera list. Returns whether discovery
    // wants to run again later.
    bool Rescan();
    void Notify(const std::vector<StatusChange>& changes);
    void NotifyTorch(const std::string& name,
                     ::aidl::android::hardware::camera::common::TorchModeStatus status);
    int InternalCountLocked() const;

    const Properties properties_;
    // May be null.
    const std::unique_ptr<CameraHwdb> hwdb_;

    std::mutex lock_;
    std::condition_variable changed_;
    // By CameraCandidate::key.
    std::map<std::string, Camera> cameras_;
    CameraIdAllocator ids_;
    const std::shared_ptr<PipelineAllocator> pipelines_ = std::make_shared<PipelineAllocator>();

    // Serializes calls into the framework, so that status changes arrive in
    // order. lock_ may be taken while holding it, never the other way round.
    std::mutex callback_lock_;
    std::shared_ptr<provider::ICameraProviderCallback> callback_;

    // Destroyed first, so that its thread no longer runs Rescan().
    std::unique_ptr<DeviceMonitor> monitor_;
};

}  // namespace aidl::android::hardware::camera::mainline
