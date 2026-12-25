/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <functional>
#include <memory>
#include <mutex>
#include <thread>

#include <android-base/result.h>

#include "session/RequestSettings.h"
#include "session/SessionLens.h"

namespace aidl::android::hardware::camera::mainline {

// The lens of a logical multi-camera that may be used next: it streams, and a
// thread keeps its exposure, white balance and focus up to date, so that it can
// take over without a pause.
class StandbyLens {
  public:
    // Opens and configures the lens, or hands over one that is open. Runs in
    // the thread, as opening one takes a while.
    using Opener = std::function<::android::base::Result<std::unique_ptr<SessionLens>>()>;

    StandbyLens(Opener opener, const RequestSettings& settings);
    // Closes the lens, unless Take() was called.
    ~StandbyLens();

    void Update(const RequestSettings& settings);
    // Its images are fit to be shown.
    bool Ready() const;
    // It could not be opened, or stopped delivering frames.
    bool Failed() const;
    // Another camera waits for its path.
    bool Wanted() const;

    // Asks the thread to end after its current frame, without waiting for it.
    void Finish();
    bool finishing() const;
    bool Finished() const;
    // The lens, still streaming. Waits for the thread. Null if it failed.
    std::unique_ptr<SessionLens> Take();

  private:
    void Run(const Opener& opener);

    mutable std::mutex lock_;
    RequestSettings settings_;
    bool finishing_ = false;
    bool finished_ = false;
    bool failed_ = false;
    bool ready_ = false;
    bool wanted_ = false;

    // Belongs to the thread while that runs.
    std::unique_ptr<SessionLens> lens_;
    std::thread thread_;
};

}  // namespace aidl::android::hardware::camera::mainline
