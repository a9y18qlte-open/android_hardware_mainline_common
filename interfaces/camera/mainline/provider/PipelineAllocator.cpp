/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#include "provider/PipelineAllocator.h"

#include <algorithm>
#include <chrono>

namespace aidl::android::hardware::camera::mainline {

namespace {

// Longest time to wait for a camera that yields.
constexpr std::chrono::milliseconds kYieldTimeout{1500};

}  // namespace

std::unique_ptr<PipelineAllocator::Lease> PipelineAllocator::Acquire(
        const std::shared_ptr<const MediaPipeline>& pipeline, bool yields) {
    std::unique_lock<std::mutex> lock(lock_);
    auto lease = AcquireLocked(pipeline, yields);
    if (lease != nullptr || yields ||
        std::none_of(leases_.begin(), leases_.end(),
                     [](const Lease* held) { return held->yields_; })) {
        return lease;
    }
    const auto wanted = wanted_.insert(wanted_.end(), pipeline.get());
    released_.wait_for(lock, kYieldTimeout, [&] {
        lease = AcquireLocked(pipeline, yields);
        return lease != nullptr;
    });
    wanted_.erase(wanted);
    return lease;
}

std::unique_ptr<PipelineAllocator::Lease> PipelineAllocator::AcquireLocked(
        const std::shared_ptr<const MediaPipeline>& pipeline, bool yields) {
    for (auto candidate = pipeline; candidate != nullptr; candidate = candidate->alternative) {
        if (std::all_of(leases_.begin(), leases_.end(), [&](const Lease* lease) {
                return Independent(*lease->pipeline(), *candidate);
            })) {
            std::unique_ptr<Lease> lease(new Lease(shared_from_this(), candidate, yields));
            leases_.push_back(lease.get());
            return lease;
        }
    }
    return nullptr;
}

void PipelineAllocator::Release(const Lease* lease) {
    {
        std::lock_guard<std::mutex> lock(lock_);
        leases_.remove(lease);
    }
    released_.notify_all();
}

bool PipelineAllocator::Wanted(const MediaPipeline& pipeline) {
    std::lock_guard<std::mutex> lock(lock_);
    return std::any_of(wanted_.begin(), wanted_.end(), [&](const MediaPipeline* wanted) {
        for (; wanted != nullptr; wanted = wanted->alternative.get()) {
            if (!Independent(pipeline, *wanted)) return true;
        }
        return false;
    });
}

}  // namespace aidl::android::hardware::camera::mainline
