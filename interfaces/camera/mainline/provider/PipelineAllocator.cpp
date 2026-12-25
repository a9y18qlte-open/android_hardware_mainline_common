/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#include "provider/PipelineAllocator.h"

#include <algorithm>

namespace aidl::android::hardware::camera::mainline {

std::unique_ptr<PipelineAllocator::Lease> PipelineAllocator::Acquire(
        const std::shared_ptr<const MediaPipeline>& pipeline) {
    std::lock_guard<std::mutex> lock(lock_);
    for (auto candidate = pipeline; candidate != nullptr; candidate = candidate->alternative) {
        if (std::all_of(leases_.begin(), leases_.end(), [&](const Lease* lease) {
                return Independent(*lease->pipeline(), *candidate);
            })) {
            std::unique_ptr<Lease> lease(new Lease(shared_from_this(), candidate));
            leases_.push_back(lease.get());
            return lease;
        }
    }
    return nullptr;
}

void PipelineAllocator::Release(const Lease* lease) {
    std::lock_guard<std::mutex> lock(lock_);
    leases_.remove(lease);
}

}  // namespace aidl::android::hardware::camera::mainline
