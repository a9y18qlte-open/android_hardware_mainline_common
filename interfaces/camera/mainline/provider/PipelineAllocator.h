/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <condition_variable>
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
        // Another camera waits for a path that this one is in the way of.
        bool Wanted() const { return allocator_->Wanted(*pipeline_); }

      private:
        friend class PipelineAllocator;
        Lease(std::shared_ptr<PipelineAllocator> allocator,
              std::shared_ptr<const MediaPipeline> pipeline, bool yields)
            : allocator_(std::move(allocator)), pipeline_(std::move(pipeline)), yields_(yields) {}

        const std::shared_ptr<PipelineAllocator> allocator_;
        const std::shared_ptr<const MediaPipeline> pipeline_;
        const bool yields_;
    };

    // The first of `pipeline` and its alternatives that nothing in use gets in
    // the way of, null if there is none. A holder that `yields` looks at
    // Lease::Wanted() and makes room soon; others wait for that.
    std::unique_ptr<Lease> Acquire(const std::shared_ptr<const MediaPipeline>& pipeline,
                                   bool yields = false);

  private:
    std::unique_ptr<Lease> AcquireLocked(const std::shared_ptr<const MediaPipeline>& pipeline,
                                         bool yields);
    void Release(const Lease* lease);
    bool Wanted(const MediaPipeline& pipeline);

    std::mutex lock_;
    std::condition_variable released_;
    std::list<const Lease*> leases_;
    // What Acquire() waits for.
    std::list<const MediaPipeline*> wanted_;
};

}  // namespace aidl::android::hardware::camera::mainline
