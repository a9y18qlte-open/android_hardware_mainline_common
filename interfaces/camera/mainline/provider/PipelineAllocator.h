/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <list>
#include <memory>
#include <mutex>

#include "provider/MediaPipeline.h"

namespace aidl::android::hardware::camera::mainline {

// Hands out the paths through media devices to the cameras that are open, so
// that no two of them share a stage.
class PipelineAllocator : public std::enable_shared_from_this<PipelineAllocator> {
  public:
    // A path in use, until it is destroyed.
    class Lease {
      public:
        ~Lease() { allocator_->Release(this); }
        Lease(const Lease&) = delete;
        Lease& operator=(const Lease&) = delete;

        const std::shared_ptr<const MediaPipeline>& pipeline() const { return pipeline_; }

      private:
        friend class PipelineAllocator;
        Lease(std::shared_ptr<PipelineAllocator> allocator,
              std::shared_ptr<const MediaPipeline> pipeline)
            : allocator_(std::move(allocator)), pipeline_(std::move(pipeline)) {}

        const std::shared_ptr<PipelineAllocator> allocator_;
        const std::shared_ptr<const MediaPipeline> pipeline_;
    };

    // The first of `pipeline` and its alternatives that nothing in use gets in
    // the way of, null if there is none.
    std::unique_ptr<Lease> Acquire(const std::shared_ptr<const MediaPipeline>& pipeline);

  private:
    void Release(const Lease* lease);

    std::mutex lock_;
    std::list<const Lease*> leases_;
};

}  // namespace aidl::android::hardware::camera::mainline
