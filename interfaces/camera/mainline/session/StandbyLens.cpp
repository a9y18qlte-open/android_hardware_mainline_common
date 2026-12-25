/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "MainlineCamera_Session"

#include "session/StandbyLens.h"


#include <android-base/logging.h>
#include <system/camera_metadata.h>

namespace aidl::android::hardware::camera::mainline {

namespace {

// Frames before the lens is ready at the earliest, and at the latest when the
// exposure, white balance or focus do not settle.
constexpr int kMinFrames = 3;
constexpr int kMaxFrames = 45;
// Failures in a row that end it.
constexpr int kMaxFailures = 3;

}  // namespace

StandbyLens::StandbyLens(Opener opener, const RequestSettings& settings) : settings_(settings) {
    thread_ = std::thread([this, opener = std::move(opener)] { Run(opener); });
}

StandbyLens::~StandbyLens() {
    Finish();
    if (thread_.joinable()) thread_.join();
}

void StandbyLens::Update(const RequestSettings& settings) {
    std::lock_guard<std::mutex> lock(lock_);
    const uint8_t trigger = settings_.af_trigger;
    settings_ = settings;
    // One that the thread has not seen yet.
    if (settings_.af_trigger == ANDROID_CONTROL_AF_TRIGGER_IDLE) settings_.af_trigger = trigger;
}

bool StandbyLens::Ready() const {
    std::lock_guard<std::mutex> lock(lock_);
    return ready_ && !failed_;
}

bool StandbyLens::Failed() const {
    std::lock_guard<std::mutex> lock(lock_);
    return failed_;
}

bool StandbyLens::Wanted() const {
    std::lock_guard<std::mutex> lock(lock_);
    return wanted_;
}

void StandbyLens::Finish() {
    std::lock_guard<std::mutex> lock(lock_);
    finishing_ = true;
}

bool StandbyLens::finishing() const {
    std::lock_guard<std::mutex> lock(lock_);
    return finishing_;
}

bool StandbyLens::Finished() const {
    std::lock_guard<std::mutex> lock(lock_);
    return finished_;
}

std::unique_ptr<SessionLens> StandbyLens::Take() {
    Finish();
    if (thread_.joinable()) thread_.join();
    return std::move(lens_);
}

void StandbyLens::Run(const Opener& opener) {
    auto opened = opener();
    if (opened.ok()) {
        lens_ = std::move(*opened);
    } else {
        LOG(WARNING) << "no lens on standby: " << opened.error().message();
    }

    int frames = 0;
    int failures = lens_ != nullptr ? 0 : kMaxFailures;
    while (failures < kMaxFailures) {
        RequestSettings settings;
        {
            std::lock_guard<std::mutex> lock(lock_);
            if (finishing_) break;
            settings = settings_;
            settings_.af_trigger = ANDROID_CONTROL_AF_TRIGGER_IDLE;
        }
        CaptureStream& stream = lens_->stream();
        auto metered = stream.Prepare(settings);
        if (metered.ok()) metered = stream.Meter();
        if (!metered.ok()) {
            LOG(WARNING) << "lens on standby: " << metered.error().message();
            ++failures;
            continue;
        }
        failures = 0;
        ++frames;
        const bool settled = stream.exposure().ae_settled && stream.exposure().awb_settled &&
                             !stream.focus().moving;
        std::lock_guard<std::mutex> lock(lock_);
        ready_ = frames >= kMaxFrames || (frames >= kMinFrames && (ready_ || settled));
        wanted_ = lens_->Wanted();
    }

    std::lock_guard<std::mutex> lock(lock_);
    if (failures >= kMaxFailures) {
        failed_ = true;
        lens_.reset();
    }
    finished_ = true;
}

}  // namespace aidl::android::hardware::camera::mainline
