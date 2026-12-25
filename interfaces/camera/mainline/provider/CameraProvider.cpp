/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "MainlineCamera_Provider"

#include "provider/CameraProvider.h"

#include <unistd.h>

#include <algorithm>
#include <set>

#include <android-base/logging.h>
#include <android-base/strings.h>

#include "bokeh/Bokeh.h"
#include "device/LensSet.h"
#include "isp/IspTuning.h"
#include "stab/GlWarper.h"
#include "stab/GyroSource.h"
#include "utils/Status.h"

namespace aidl::android::hardware::camera::mainline {

namespace {

using ::aidl::android::hardware::camera::common::CameraDeviceStatus;
using ::aidl::android::hardware::camera::common::Status;
using ::aidl::android::hardware::camera::common::TorchModeStatus;

constexpr char kDeviceNamePrefix[] = "device@1.1/internal/";
// What the framework lets the open cameras cost together.
constexpr int32_t kAllResources = 100;
// Key of the logical multi-camera, which is no device.
constexpr char kLogicalKey[] = "logical";

}  // namespace

CameraProvider::CameraProvider(const Properties& properties)
    : properties_(properties), hwdb_(CameraHwdb::Load()), ids_(properties.external_id_offset) {}

CameraProvider::~CameraProvider() {
    monitor_.reset();
}

void CameraProvider::Start() {
    Rescan();
    monitor_ = std::make_unique<DeviceMonitor>("/dev", [this] { return Rescan(); });
    monitor_->Start();
}

bool CameraProvider::WaitForInternalCameras(int count, std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lock(lock_);
    LOG(INFO) << "waiting up to " << timeout.count() << " ms for " << count
              << " internal camera(s), " << InternalCountLocked() << " present";
    const bool ok =
            changed_.wait_for(lock, timeout, [&] { return InternalCountLocked() >= count; });
    if (!ok) {
        LOG(WARNING) << "only " << InternalCountLocked() << " of " << count
                     << " internal camera(s) appeared in time";
    }
    return ok;
}

int CameraProvider::InternalCountLocked() const {
    return static_cast<int>(std::count_if(cameras_.begin(), cameras_.end(), [](const auto& entry) {
        return entry.second.candidate.internal && entry.first != kLogicalKey;
    }));
}

bool CameraProvider::Rescan() {
    std::vector<StatusChange> changes;
    bool retry;
    {
        std::lock_guard<std::mutex> lock(lock_);

        std::vector<CameraCandidate> known;
        for (const auto& [key, camera] : cameras_) {
            if (key != kLogicalKey) known.push_back(camera.candidate);
        }
        DiscoveryResult result = DiscoverCameras(properties_, hwdb_.get(), known);
        retry = result.retry;

        // Removed cameras. A camera whose capture node changed (e.g. replugged
        // while the old node was still open) is removed and added again; it
        // keeps its ID.
        for (auto it = cameras_.begin(); it != cameras_.end();) {
            // The logical multi-camera is made of internal ones, which stay.
            const bool present =
                    it->second.description->lenses() != nullptr ||
                    std::any_of(result.cameras.begin(), result.cameras.end(),
                                [&](const CameraCandidate& candidate) {
                                    return candidate.key == it->first &&
                                           candidate.info.path == it->second.candidate.info.path;
                                });
            if (present) {
                ++it;
                continue;
            }
            LOG(INFO) << "camera " << it->second.name << " (" << it->first << ") removed";
            changes.push_back({it->second.name, CameraDeviceStatus::NOT_PRESENT});
            it->second.device->Disconnect();
            ids_.Release(it->first);
            it = cameras_.erase(it);
        }

        // New cameras, internal ones first (back before front, as apps
        // expect camera 0 to face back) and in a stable order so that their
        // IDs do not depend on the probe order.
        std::vector<CameraCandidate> added;
        for (auto& candidate : result.cameras) {
            if (cameras_.count(candidate.key) == 0) added.push_back(std::move(candidate));
        }
        std::sort(added.begin(), added.end(),
                  [](const CameraCandidate& a, const CameraCandidate& b) {
                      if (a.internal != b.internal) return a.internal;
                      if (a.internal && a.facing != b.facing) return a.facing == Facing::kBack;
                      return ComesBefore(a, b);
                  });
        const auto first_front = std::find_if(added.begin(), added.end(), [](const CameraCandidate& c) {
            return c.internal && c.facing == Facing::kFront;
        });
        if (first_front != added.end() && first_front - added.begin() > 1 &&
            added.front().internal && added.front().facing == Facing::kBack) {
            std::rotate(added.begin() + 1, first_front, first_front + 1);
        }
        std::set<std::string> added_keys;
        std::map<std::string, std::shared_ptr<Flash>> added_flashes;
        for (auto& candidate : added) {
            candidate.gyroscope = candidate.internal && GyroSource::HasGyroscope();
            candidate.gpu_scaling = candidate.internal && candidate.pipeline != nullptr &&
                                    !candidate.pipeline->isp_paths.empty() &&
                                    GlWarper::IsAvailable();
            auto flash = candidate.flash_leds.empty() ? nullptr : Flash::Open(candidate.flash_leds);
            auto description = CameraDescription::Create(candidate, flash ? flash->max_level() : 0);
            if (description == nullptr) {
                LOG(ERROR) << "camera " << candidate.key << " is not usable, skipped";
                continue;
            }
            Camera camera;
            camera.id = ids_.Allocate(candidate.key, candidate.internal);
            camera.name = kDeviceNamePrefix + std::to_string(camera.id);
            if (flash != nullptr) {
                LOG(INFO) << "camera " << camera.name << ": flash "
                          << ::android::base::Join(candidate.flash_leds, ", ") << ", "
                          << flash->max_level() << " torch level(s)";
            }
            camera.description = description;
            camera.candidate = std::move(candidate);
            added_flashes[camera.candidate.key] = std::move(flash);
            added_keys.insert(camera.candidate.key);
            cameras_.emplace(camera.candidate.key, std::move(camera));
        }
        ResolveBokehLocked(added_keys);
        for (const std::string& key : added_keys) {
            Camera& camera = cameras_.at(key);
            camera.device = MakeDevice(camera, std::move(added_flashes[key]));
            LOG(INFO) << "camera " << camera.name << " (" << camera.candidate.key << ") added, "
                      << (camera.candidate.internal ? "internal" : "external");
            changes.push_back({camera.name, CameraDeviceStatus::PRESENT});
        }
        if (const std::string name = AddLogicalCameraLocked(); !name.empty()) {
            changes.push_back({name, CameraDeviceStatus::PRESENT});
        }
    }
    changed_.notify_all();
    Notify(changes);
    return retry;
}

std::shared_ptr<CameraDevice> CameraProvider::MakeDevice(const Camera& camera,
                                                         std::shared_ptr<Flash> flash) {
    if (flash != nullptr) {
        flash->SetTorchListener([this, name = camera.name](TorchModeStatus status) {
            NotifyTorch(name, status);
        });
    }
    std::function<CameraDevice::ResourceCost()> cost;
    if (camera.candidate.pipeline != nullptr) {
        cost = [this, name = camera.name] { return Cost(name); };
    }
    return ndk::SharedRefBase::make<CameraDevice>(camera.name, camera.description,
                                                  std::move(flash), DeviceOpeners(),
                                                  CreateGrallocBuffers, pipelines_,
                                                  std::move(cost));
}

void CameraProvider::ResolveBokehLocked(const std::set<std::string>& added_keys) {
    for (const std::string& key : added_keys) {
        auto it = cameras_.find(key);
        if (it == cameras_.end() || !it->second.candidate.internal ||
            !it->second.candidate.properties.tuning.has_value()) {
            continue;
        }
        Camera& camera = it->second;
        auto tuning = LoadIspTuning(*camera.candidate.properties.tuning);
        if (!tuning.has_value() || !tuning->bokeh.has_value()) continue;
        BokehConfig config = *tuning->bokeh;
        if (!ApplyBokehOverrides(&config)) {
            LOG(INFO) << camera.name << ": bokeh disabled by property or incomplete config";
            continue;
        }
        if (access(config.helper.c_str(), X_OK) != 0) {
            LOG(INFO) << camera.name << ": bokeh helper not executable: " << config.helper;
            continue;
        }
        const Camera* depth = nullptr;
        for (const auto& [other_key, other] : cameras_) {
            if (other_key == key || other_key == kLogicalKey || !other.candidate.internal) continue;
            const bool id_match = std::to_string(other.id) == config.depth_camera;
            const bool sel_match =
                    std::find(other.candidate.selectors.begin(), other.candidate.selectors.end(),
                              config.depth_camera) != other.candidate.selectors.end();
            if (id_match || sel_match) {
                depth = &other;
                break;
            }
        }
        if (depth == nullptr) {
            LOG(INFO) << camera.name << ": bokeh depth camera not found: " << config.depth_camera;
            continue;
        }
        std::vector<uint8_t> calibration;
        if (!ReadBokehCalibration(config.cal_path, config.cal_offset, config.cal_size,
                                  &calibration)) {
            LOG(INFO) << camera.name << ": bokeh calibration unreadable: " << config.cal_path
                      << " offset=" << config.cal_offset << " size=" << config.cal_size;
            continue;
        }
        BokehInfo info;
        info.helper = config.helper;
        info.depth_description = depth->description;
        info.calibration = std::move(calibration);
        info.max_size = BokehMaxSize(camera.description->planner());
        info.fov = config.fov;
        camera.description = camera.description->WithBokeh(std::move(info));
        LOG(INFO) << camera.name << ": bokeh enabled (depth " << depth->name << ", max "
                  << camera.description->bokeh()->max_size.width << "x"
                  << camera.description->bokeh()->max_size.height << ", helper " << config.helper
                  << ", cal " << config.cal_path << "@" << config.cal_offset << ")";
    }
}

std::string CameraProvider::AddLogicalCameraLocked() {
    if (properties_.logical_lenses.empty() || cameras_.count(kLogicalKey) != 0) return "";
    std::vector<Camera*> cameras;
    for (const int id : properties_.logical_lenses) {
        for (auto& [key, camera] : cameras_) {
            if (camera.id == id && camera.candidate.internal &&
                camera.candidate.pipeline != nullptr && camera.description->has_isp()) {
                cameras.push_back(&camera);
            }
        }
    }
    if (cameras.size() != properties_.logical_lenses.size()) return "";
    Camera& main = *cameras.front();

    Camera logical;
    logical.candidate = main.candidate;
    logical.candidate.key = kLogicalKey;
    logical.id = ids_.Allocate(kLogicalKey, /*internal=*/true);
    const auto name = [](int id) { return kDeviceNamePrefix + std::to_string(id); };
    if (properties_.logical_replaces_main) {
        std::swap(logical.id, main.id);
        main.name = name(main.id);
    }
    logical.name = name(logical.id);
    std::vector<Lens> lenses;
    for (const Camera* camera : cameras) {
        lenses.push_back({std::to_string(camera->id), camera->description});
    }
    const auto set = LensSet::Create(std::move(lenses));
    if (set == nullptr) {
        LOG(ERROR) << "no logical camera: the fields of view of its lenses are the same or unknown";
        if (properties_.logical_replaces_main) std::swap(logical.id, main.id);
        main.name = name(main.id);
        ids_.Release(kLogicalKey);
        return "";
    }
    main.hidden = properties_.logical_replaces_main;
    logical.description = CameraDescription::CreateLogical(set);
    const auto& leds = logical.candidate.flash_leds;
    logical.device = MakeDevice(logical, leds.empty() ? nullptr : Flash::Open(leds));
    LOG(INFO) << "logical camera " << logical.name << " added, zoom ratio " << set->min_zoom()
              << " to " << set->max_zoom();
    return cameras_.emplace(kLogicalKey, std::move(logical)).first->second.name;
}

void CameraProvider::Notify(const std::vector<StatusChange>& changes) {
    std::lock_guard<std::mutex> lock(callback_lock_);
    if (callback_ == nullptr) return;
    for (const auto& change : changes) {
        const auto status = callback_->cameraDeviceStatusChange(change.name, change.status);
        if (!status.isOk()) {
            LOG(WARNING) << "cameraDeviceStatusChange(" << change.name
                         << "): " << status.getDescription();
        }
    }
}

void CameraProvider::NotifyTorch(const std::string& name, TorchModeStatus status) {
    std::lock_guard<std::mutex> lock(callback_lock_);
    if (callback_ == nullptr) return;
    if (const auto result = callback_->torchModeStatusChange(name, status); !result.isOk()) {
        LOG(WARNING) << "torchModeStatusChange(" << name << "): " << result.getDescription();
    }
}

::ndk::ScopedAStatus CameraProvider::setCallback(
        const std::shared_ptr<provider::ICameraProviderCallback>& callback) {
    if (callback == nullptr) return ToBinderStatus(Status::ILLEGAL_ARGUMENT);

    std::lock_guard<std::mutex> callback_lock(callback_lock_);
    callback_ = callback;

    // External cameras are only known to the framework through the callback.
    // Internal ones are reported by getCameraIdList().
    std::vector<std::string> external;
    {
        std::lock_guard<std::mutex> lock(lock_);
        for (const auto& [key, camera] : cameras_) {
            if (!camera.candidate.internal) external.push_back(camera.name);
        }
    }
    for (const auto& name : external) {
        callback_->cameraDeviceStatusChange(name, CameraDeviceStatus::PRESENT);
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus CameraProvider::getVendorTags(
        std::vector<::aidl::android::hardware::camera::common::VendorTagSection>* tags) {
    tags->clear();
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus CameraProvider::getCameraIdList(std::vector<std::string>* ids) {
    std::lock_guard<std::mutex> lock(lock_);
    std::vector<std::pair<int, std::string>> internal;
    for (const auto& [key, camera] : cameras_) {
        if (camera.candidate.internal && !camera.hidden) internal.emplace_back(camera.id, camera.name);
    }
    std::sort(internal.begin(), internal.end());
    ids->clear();
    for (auto& [id, name] : internal) ids->push_back(std::move(name));
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus CameraProvider::getCameraDeviceInterface(
        const std::string& name, std::shared_ptr<device::ICameraDevice>* device) {
    *device = nullptr;
    std::lock_guard<std::mutex> lock(lock_);
    for (const auto& [key, camera] : cameras_) {
        if (camera.name == name && !camera.hidden) {
            *device = camera.device;
            return ::ndk::ScopedAStatus::ok();
        }
    }
    LOG(WARNING) << "getCameraDeviceInterface: unknown camera " << name;
    return ToBinderStatus(Status::ILLEGAL_ARGUMENT);
}

::ndk::ScopedAStatus CameraProvider::notifyDeviceStateChange(int64_t /*state*/) {
    return ::ndk::ScopedAStatus::ok();
}

bool CameraProvider::Conflict(const Camera& a, const Camera& b) {
    const auto part_of = [](const Camera& lens, const Camera& logical) {
        const auto& set = logical.description->lenses();
        return set != nullptr &&
               std::any_of(set->lenses().begin(), set->lenses().end(), [&](const Lens& entry) {
                   return entry.id == std::to_string(lens.id);
               });
    };
    // Next to a camera that is no part of it, a logical one makes do with its
    // main lens.
    return part_of(a, b) || part_of(b, a) ||
           !CanStreamTogether(*a.candidate.pipeline, *b.candidate.pipeline);
}

CameraDevice::ResourceCost CameraProvider::Cost(const std::string& name) {
    std::lock_guard<std::mutex> lock(lock_);
    CameraDevice::ResourceCost cost;
    cost.resourceCost = kAllResources;
    const auto camera = std::find_if(cameras_.begin(), cameras_.end(),
                                     [&](const auto& entry) { return entry.second.name == name; });
    if (camera == cameras_.end()) return cost;
    // At most two at a time: each takes much of the CPU and memory bandwidth.
    if (camera->second.candidate.pipeline->alternative != nullptr) {
        cost.resourceCost = kAllResources / 2;
    }
    for (const auto& [key, other] : cameras_) {
        if (other.name != name && !other.hidden && other.candidate.pipeline != nullptr &&
            Conflict(camera->second, other)) {
            cost.conflictingDevices.push_back(other.name);
        }
    }
    return cost;
}

std::vector<std::array<const CameraProvider::Camera*, 2>> CameraProvider::ConcurrentPairsLocked()
        const {
    // Plain capture nodes are left out: whether two of them can stream at once
    // depends on the bus bandwidth, which is not known up front.
    std::map<int, const Camera*> cameras;
    for (const auto& [key, camera] : cameras_) {
        const auto& pipeline = camera.candidate.pipeline;
        if (camera.candidate.internal && !camera.hidden && pipeline != nullptr && pipeline->alternative != nullptr &&
            camera.description->SupportsConcurrentStreams()) {
            cameras.emplace(camera.id, &camera);
        }
    }
    std::vector<std::array<const Camera*, 2>> pairs;
    for (auto first = cameras.begin(); first != cameras.end(); ++first) {
        for (auto second = std::next(first); second != cameras.end(); ++second) {
            if (!Conflict(*first->second, *second->second)) {
                pairs.push_back({first->second, second->second});
            }
        }
    }
    return pairs;
}

::ndk::ScopedAStatus CameraProvider::getConcurrentCameraIds(
        std::vector<provider::ConcurrentCameraIdCombination>* combinations) {
    std::lock_guard<std::mutex> lock(lock_);
    combinations->clear();
    for (const auto& [first, second] : ConcurrentPairsLocked()) {
        combinations->push_back(
                {.combination = {std::to_string(first->id), std::to_string(second->id)}});
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus CameraProvider::isConcurrentStreamCombinationSupported(
        const std::vector<provider::CameraIdAndStreamCombination>& configs, bool* supported) {
    *supported = false;
    std::lock_guard<std::mutex> lock(lock_);
    std::set<int> ids;
    for (const auto& config : configs) {
        const auto camera =
                std::find_if(cameras_.begin(), cameras_.end(), [&](const auto& entry) {
                    return std::to_string(entry.second.id) == config.cameraId;
                });
        if (camera == cameras_.end()) {
            LOG(ERROR) << "no camera " << config.cameraId;
            return ToBinderStatus(Status::ILLEGAL_ARGUMENT);
        }
        std::string why;
        if (!ids.insert(camera->second.id).second) return ::ndk::ScopedAStatus::ok();
        if (!camera->second.description->PlanConcurrentStreams(config.streamConfiguration, &why)) {
            LOG(DEBUG) << camera->second.name << ": not next to another camera: " << why;
            return ::ndk::ScopedAStatus::ok();
        }
    }
    for (const auto& [first, second] : ConcurrentPairsLocked()) {
        const std::set<int> pair = {first->id, second->id};
        *supported |= !ids.empty() &&
                      std::includes(pair.begin(), pair.end(), ids.begin(), ids.end());
    }
    return ::ndk::ScopedAStatus::ok();
}

}  // namespace aidl::android::hardware::camera::mainline
