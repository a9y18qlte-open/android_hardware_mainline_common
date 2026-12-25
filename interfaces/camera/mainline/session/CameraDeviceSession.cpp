/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "MainlineCamera_Session"

#include "session/CameraDeviceSession.h"

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstring>
#include <future>
#include <set>

#include <aidl/android/hardware/graphics/common/BufferUsage.h>
#include <android-base/logging.h>
#include <android-base/properties.h>
#include <android/sync.h>
#include <system/camera_metadata.h>

#include "convert/FormatConverter.h"
#include "device/RequestTemplates.h"
#include "isp/BayerFormat.h"
#include "isp/IspTuning.h"
#include "isp/ToneMap.h"
#include "jpeg/JpegOutput.h"
#include "session/RequestSettings.h"
#include "utils/Status.h"

namespace aidl::android::hardware::camera::mainline {

namespace {

using ::aidl::android::hardware::camera::common::Status;
using ::aidl::android::hardware::common::NativeHandle;
using ::aidl::android::hardware::common::fmq::MQDescriptor;
using ::aidl::android::hardware::common::fmq::SynchronizedReadWrite;
using ::aidl::android::hardware::graphics::common::BufferUsage;
using ::aidl::android::hardware::graphics::common::PixelFormat;
using device::BufferStatus;
using device::CaptureRequest;
using device::CaptureResult;
using device::ErrorCode;
using device::ErrorMsg;
using device::NotifyMsg;
using device::ShutterMsg;
using device::StreamBuffer;

// Size of the request and result metadata queues.
constexpr size_t kMetadataQueueSize = 1 << 20;

// Longest time to wait for the consumer to release an output buffer.
constexpr int kAcquireFenceTimeoutMs = 1000;

// Longest strobe of the flash; it goes off as soon as its frame is there.
constexpr std::chrono::milliseconds kStrobeLimit{1000};
// Longest time to measure the light before a strobe.
constexpr int64_t kMaxMeterNs = 1'500'000'000;

// Time until a lens is tried again that could not be on standby.
constexpr int64_t kStandbyRetryNs = 2'000'000'000;
// The first frame of a lens that takes over is read out this much later than
// the last one of the other lens: half a frame at 30 fps.
constexpr int64_t kTakeOverGapNs = 16'000'000;

// What is left of the difference between where two lenses look after a frame.
constexpr double kViewShiftDecay = 0.85;

int64_t NowNs(clockid_t clock = CLOCK_MONOTONIC) {
    timespec ts;
    clock_gettime(clock, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1'000'000'000LL + ts.tv_nsec;
}

bool IsEmpty(const NativeHandle& handle) {
    return handle.fds.empty() && handle.ints.empty();
}

// The pixel format buffers of a stream are allocated with.
PixelFormat EffectiveFormat(const device::Stream& stream, bool prefer_rgb) {
    if (stream.format != PixelFormat::IMPLEMENTATION_DEFINED) return stream.format;
    // Video encoders want YUV; everything else may get RGB when preferred,
    // which GPU based consumers handle best.
    const bool encoder = (static_cast<int64_t>(stream.usage) &
                          static_cast<int64_t>(BufferUsage::VIDEO_ENCODER)) != 0;
    return prefer_rgb && !encoder ? PixelFormat::RGBA_8888 : PixelFormat::YCBCR_420_888;
}

// Batches of a high speed video stream whose buffers can be with the HAL.
constexpr int32_t kHighSpeedBatches = 3;

// Whether every output can be scaled from the capture size times `scale`,
// after cropping to its aspect ratio, without enlarging it by more than 35%,
// so that 1080p video comes from the half size capture: the software ISP
// can't process two thirds of the binned frame at 30 fps.
bool Fits(const Size& size, SoftIsp::Scale scale, const std::vector<Size>& outputs) {
    const Size capture = {static_cast<int32_t>(SoftIsp::Scaled(size.width, scale)),
                          static_cast<int32_t>(SoftIsp::Scaled(size.height, scale))};
    for (const auto& output : outputs) {
        const int64_t crop_width = std::min<int64_t>(
                capture.width, static_cast<int64_t>(capture.height) * output.width / output.height);
        const int64_t crop_height = std::min<int64_t>(
                capture.height, static_cast<int64_t>(capture.width) * output.height / output.width);
        if (20 * static_cast<int64_t>(output.width) > 27 * crop_width ||
            20 * static_cast<int64_t>(output.height) > 27 * crop_height) {
            return false;
        }
    }
    return true;
}

// Size of the frames, scaled down from the capture size to no less than half,
// that every output can be cut out of without enlarging it.
Size ImageSize(const Size& capture, const std::vector<Size>& outputs) {
    double scale = 0.5;
    for (const auto& output : outputs) {
        scale = std::max({scale, static_cast<double>(output.width) / capture.width,
                          static_cast<double>(output.height) / capture.height});
    }
    scale = std::min(scale, 1.0);
    return {static_cast<int32_t>(std::lround(capture.width * scale)),
            static_cast<int32_t>(std::lround(capture.height * scale))};
}

CapturePlan MakePlan(const CaptureMode& mode, const std::vector<Size>& outputs) {
    if (!IsIspPixelFormat(mode.fourcc)) return {mode};
    const Size image = ImageSize(mode.size, outputs);
    for (const SoftIsp::Scale scale : {SoftIsp::kHalf, SoftIsp::Scale{2, 3}}) {
        if (Fits(mode.size, scale, outputs)) return {mode, scale, image};
    }
    return {mode, SoftIsp::kFull, image};
}

// Moves a field of view by shares of its size, within the array.
Rect Shifted(const Rect& region, const ViewShift& shift, Size array) {
    Rect shifted = region;
    shifted.x = std::clamp(region.x + static_cast<int32_t>(std::lround(shift.x * region.width)),
                           0, std::max(0, array.width - region.width));
    shifted.y = std::clamp(region.y + static_cast<int32_t>(std::lround(shift.y * region.height)),
                           0, std::max(0, array.height - region.height));
    return shifted;
}

// Whether video stabilisation applies to such an output.
bool IsVideo(PixelFormat format) {
    return format == PixelFormat::YCBCR_420_888 || format == PixelFormat::RGBA_8888;
}

// Longest time without a request before stabilisation stops.
constexpr std::chrono::seconds kStabilizationIdle{1};

bool SamePlan(const CapturePlan& a, const CapturePlan& b) {
    return a.mode.fourcc == b.mode.fourcc && a.mode.size == b.mode.size && a.scale == b.scale;
}

}  // namespace

std::shared_ptr<CameraDeviceSession> CameraDeviceSession::Create(
        std::string name, std::shared_ptr<const CameraDescription> description,
        std::shared_ptr<device::ICameraDeviceCallback> callback, const DeviceOpeners& open,
        std::shared_ptr<GraphicBuffers> buffers, Status* status, std::shared_ptr<Flash> flash,
        std::shared_ptr<PipelineAllocator> pipelines) {
    // A logical multi-camera starts with its main lens.
    const auto& lenses = description->lenses();
    auto lens = SessionLens::Open(
            lenses != nullptr ? (*lenses)[lenses->main()].description : description, open,
            pipelines, /*yields=*/lenses != nullptr);
    if (!lens.ok()) {
        LOG(ERROR) << name << ": " << lens.error().message();
        const int code = lens.error().code().value();
        *status = code == ENODEV || code == ENOENT ? Status::CAMERA_DISCONNECTED
                  : code == EBUSY                  ? Status::CAMERA_IN_USE
                  : code == EUSERS                 ? Status::MAX_CAMERAS_IN_USE
                                                   : Status::INTERNAL_ERROR;
        return nullptr;
    }

    auto session = ::ndk::SharedRefBase::make<CameraDeviceSession>(
            std::move(name), std::move(description), std::move(callback), std::move(*lens), open,
            std::move(pipelines), std::move(buffers), std::move(flash));
    if (session->request_queue_ == nullptr || session->result_queue_ == nullptr) {
        *status = Status::INTERNAL_ERROR;
        return nullptr;
    }
    session->worker_ = std::thread([raw = session.get()] { raw->Run(); });
    LOG(INFO) << session->name_ << ": session opened";
    *status = Status::OK;
    return session;
}

CameraDeviceSession::CameraDeviceSession(std::string name,
                                         std::shared_ptr<const CameraDescription> description,
                                         std::shared_ptr<device::ICameraDeviceCallback> callback,
                                         std::unique_ptr<SessionLens> lens,
                                         const DeviceOpeners& open,
                                         std::shared_ptr<PipelineAllocator> pipelines,
                                         std::shared_ptr<GraphicBuffers> buffers,
                                         std::shared_ptr<Flash> flash)
    : name_(std::move(name)),
      description_(std::move(description)),
      callback_(std::move(callback)),
      buffers_(std::move(buffers)),
      flash_(std::move(flash)),
      open_(open),
      pipelines_(std::move(pipelines)),
      lens_(std::move(lens)),
      lens_index_(description_->lenses() != nullptr ? description_->lenses()->main() : 0),
      flash_control_(flash_ != nullptr) {
    jpeg_context_.characteristics = &description_->characteristics();
    jpeg_context_.make = ::android::base::GetProperty("ro.product.manufacturer", "");
    // External cameras are their own product.
    jpeg_context_.model = description_->internal()
                                  ? ::android::base::GetProperty("ro.product.model", "")
                                  : description_->candidate().info.card;
    request_queue_ = std::make_unique<MetadataQueue>(kMetadataQueueSize, false);
    if (!request_queue_->isValid()) {
        LOG(ERROR) << name_ << ": invalid request metadata queue";
        request_queue_.reset();
    }
    result_queue_ = std::make_unique<MetadataQueue>(kMetadataQueueSize, false);
    if (!result_queue_->isValid()) {
        LOG(ERROR) << name_ << ": invalid result metadata queue";
        result_queue_.reset();
    }
}

CameraDeviceSession::~CameraDeviceSession() {
    close();
}

bool CameraDeviceSession::IsClosed() {
    std::lock_guard<std::mutex> lock(lock_);
    return closed_;
}

::ndk::ScopedAStatus CameraDeviceSession::close() {
    {
        std::lock_guard<std::mutex> lock(lock_);
        if (closed_) return ::ndk::ScopedAStatus::ok();
        // Pending requests are returned with errors on the way out.
        stopping_ = true;
    }
    changed_.notify_all();
    if (worker_.joinable()) worker_.join();

    std::lock_guard<std::mutex> lock(lock_);
    standby_.reset();
    partner_.reset();
    bokeh_lens_.reset();
    lens_.reset();
    if (flash_ != nullptr) flash_->Release();
    FreeAllBuffersLocked();
    streams_.clear();
    closed_ = true;
    LOG(INFO) << name_ << ": session closed";
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus CameraDeviceSession::configureStreams(
        const device::StreamConfiguration& config, std::vector<device::HalStream>* hal_streams) {
    hal_streams->clear();
    std::string why;
    const auto mode = description_->PlanStreams(config, &why);
    if (!mode.has_value()) {
        LOG(ERROR) << name_ << ": configureStreams: " << why;
        return ToBinderStatus(Status::ILLEGAL_ARGUMENT);
    }

    std::lock_guard<std::mutex> lock(lock_);
    if (closed_ || stopping_) return ToBinderStatus(Status::INTERNAL_ERROR);
    if (!queue_.empty() || busy_) {
        LOG(ERROR) << name_ << ": configureStreams with requests in flight";
        return ToBinderStatus(Status::INTERNAL_ERROR);
    }

    bool stabilize = false;
    bool bokeh_session = false;
    if (!config.sessionParams.metadata.empty() &&
        config.operationMode != device::StreamConfigurationMode::CONSTRAINED_HIGH_SPEED_MODE) {
        const auto params = Metadata::FromAidl(config.sessionParams);
        if (params.has_value()) {
            stabilize = description_->stabilization().has_value() &&
                        params->GetU8(ANDROID_CONTROL_VIDEO_STABILIZATION_MODE) ==
                                ANDROID_CONTROL_VIDEO_STABILIZATION_MODE_ON;
            bokeh_session =
                    description_->bokeh().has_value() &&
                    params->GetU8(ANDROID_CONTROL_EXTENDED_SCENE_MODE) ==
                            ANDROID_CONTROL_EXTENDED_SCENE_MODE_BOKEH_STILL_CAPTURE;
        }
    }
    std::vector<SessionLens::Plan> plans;
    if (const auto& lenses = description_->lenses(); lenses != nullptr) {
        for (const auto& lens : lenses->lenses()) {
            plans.push_back(PlanLens(*lens.description, std::nullopt, config, false));
        }
    } else {
        plans.push_back(PlanLens(*description_, *mode, config, stabilize));
    }
    std::vector<HighSpeedOutput> high_speed;
    if (config.operationMode == device::StreamConfigurationMode::CONSTRAINED_HIGH_SPEED_MODE) {
        const Size size = {config.streams.front().width, config.streams.front().height};
        for (const auto& output : description_->high_speed_outputs()) {
            if (output.size == size) high_speed.push_back(output);
        }
    }

    const bool prefer_rgb = description_->candidate().prefer_rgb;
    std::map<int32_t, OutputStream> streams;
    for (const auto& stream : config.streams) {
        const PixelFormat format = EffectiveFormat(stream, prefer_rgb);
        // The framework sizes JPEG buffers itself and says so in bufferSize.
        const int32_t buffer_size = format != PixelFormat::BLOB ? 0
                                    : stream.bufferSize > 0     ? stream.bufferSize
                                                                : description_->jpeg_max_size();
        streams[stream.id] = {{stream.width, stream.height}, format, buffer_size, std::nullopt};
        if (!stream.physicalCameraId.empty()) {
            streams[stream.id].lens = description_->lenses()->Find(stream.physicalCameraId);
        }

        device::HalStream hal;
        hal.id = stream.id;
        hal.physicalCameraId = stream.physicalCameraId;
        hal.overrideFormat = format;
        hal.producerUsage = BufferUsage::CPU_WRITE_OFTEN;
        hal.consumerUsage = static_cast<BufferUsage>(0);
        const bool encoder = (static_cast<int64_t>(stream.usage) &
                              static_cast<int64_t>(BufferUsage::VIDEO_ENCODER)) != 0;
        hal.maxBuffers = !high_speed.empty() && encoder
                                 ? kHighSpeedBatches * high_speed.back().frame_rate /
                                           kHighSpeedPreviewRate
                                 : kPipelineMaxDepth;
        hal.overrideDataSpace = stream.dataSpace;
        hal.supportOffline = false;
        hal.enableHalBufferManager = false;
        hal_streams->push_back(std::move(hal));
        LOG(INFO) << name_ << ": stream " << stream.id << ": " << stream.width << "x"
                  << stream.height << " " << toString(stream.format) << " -> " << toString(format);
    }

    // Buffers of streams that are gone.
    for (auto it = buffer_cache_.begin(); it != buffer_cache_.end();) {
        if (streams.count(it->first) != 0) {
            ++it;
            continue;
        }
        for (auto& [id, handle] : it->second) buffers_->Free(handle);
        it = buffer_cache_.erase(it);
    }
    streams_ = std::move(streams);
    high_speed_ = std::move(high_speed);
    last_settings_.reset();
    plans_ = std::move(plans);
    stabilization_failed_ = false;
    upscaler_failed_ = false;
    buffers_changed_ = true;
    standby_.reset();
    standby_after_ns_ = 0;
    takeover_ns_ = 0;
    previous_view_.reset();
    view_shift_ = {};
    first_request_ = true;
    pinned_lens_.reset();
    partner_index_.reset();
    partner_.reset();
    bokeh_session_ = bokeh_session;
    bokeh_open_failed_ = false;
    bokeh_lens_warm_ = false;
    bokeh_aux_ready_ = false;
    bokeh_lens_.reset();
    if (const auto& lenses = description_->lenses(); lenses != nullptr) {
        std::set<size_t> single;
        bool raw = false;
        for (const auto& [id, stream] : streams_) {
            raw |= stream.format == PixelFormat::RAW16;
            if (stream.lens.has_value()) single.insert(*stream.lens);
        }
        if (raw || !single.empty()) {
            pinned_lens_ = single.size() < 2 || single.count(lenses->main()) != 0
                                   ? lenses->main()
                                   : *single.begin();
            single.erase(*pinned_lens_);
            if (!single.empty()) partner_index_ = *single.begin();
        }
    }
    if (lens_ != nullptr) lens_->Configure(plans_[lens_index_]);
    for (const auto& plan : plans_) {
        const CapturePlan& still = plan.still.value_or(plan.preview);
        LOG(INFO) << name_ << ": capture " << plan.preview.mode.size.width << "x"
                  << plan.preview.mode.size.height << " at " << plan.preview.scale.numerator << "/"
                  << plan.preview.scale.denominator << ", still " << still.mode.size.width << "x"
                  << still.mode.size.height << " at " << still.scale.numerator << "/"
                  << still.scale.denominator;
        if (plan.fast.has_value()) {
            LOG(INFO) << name_ << ": capture " << plan.fast->mode.size.width << "x"
                      << plan.fast->mode.size.height << " above "
                      << 1'000'000'000LL / std::max<int64_t>(
                                                   plan.preview.mode.MinFrameDurationNs(), 1)
                      << " fps";
        }
    }
    return ::ndk::ScopedAStatus::ok();
}

SessionLens::Plan CameraDeviceSession::PlanLens(const CameraDescription& description,
                                                const std::optional<CaptureMode>& mode,
                                                const device::StreamConfiguration& config,
                                                bool stabilize) const {
    // Still captures may need a larger capture mode than the other outputs;
    // those run in the mode that suits them, and still captures switch over.
    // Outputs may be larger than what a lens other than the main one captures.
    const Size largest = description.active_array();
    std::vector<Size> sizes;
    std::vector<Size> preview_sizes;
    std::vector<Size> still_sizes;
    std::vector<Size> blob_raw_sizes;
    for (const auto& stream : config.streams) {
        const Size size = {std::min(stream.width, largest.width),
                           std::min(stream.height, largest.height)};
        still_sizes.push_back(size);
        // Raw frames are not scaled.
        if (stream.format == PixelFormat::RAW16) {
            blob_raw_sizes.push_back(size);
            continue;
        }
        sizes.push_back(size);
        if (stream.format == PixelFormat::BLOB) {
            blob_raw_sizes.push_back(size);
        } else {
            preview_sizes.push_back(size);
        }
    }
    const bool needs_upscale =
            !preview_sizes.empty() && description.planner().NeedsUpscale(preview_sizes);
    const auto preview_mode = !preview_sizes.empty()
                                      ? description.planner().PlanPreview(preview_sizes)
                                      : std::nullopt;
    const bool blob_needs_larger =
            needs_upscale && preview_mode.has_value() &&
            std::any_of(blob_raw_sizes.begin(), blob_raw_sizes.end(),
                        [&](const Size& size) { return !preview_mode->size.Contains(size); });
    // The largest one covers these sizes; keep 4K video snapshots in the preview
    // mode when no BLOB/RAW stream exceeds it.
    const CaptureMode still_mode =
            needs_upscale && preview_mode.has_value() && !blob_needs_larger
                    ? *preview_mode
                    : (mode.has_value() && (!needs_upscale || blob_needs_larger)
                               ? *mode
                               : *description.planner().Plan(still_sizes));
    CapturePlan still = MakePlan(still_mode, sizes);
    CapturePlan preview = still;
    if (!preview_sizes.empty() && (preview_sizes.size() < config.streams.size() || needs_upscale)) {
        preview = MakePlan(preview_mode.value_or(still_mode), preview_sizes);
    }
    preview.upscale = std::any_of(preview_sizes.begin(), preview_sizes.end(), [&](const Size& size) {
        return !preview.mode.size.Contains(size);
    });
    if (SamePlan(preview, still)) still.upscale = preview.upscale;

    // Frame rates above what that mode reaches may take another one, which a
    // request asks for with its frame rate range.
    std::optional<CapturePlan> fast;
    int32_t max_rate = 0;
    for (const auto& range : description_->fps_ranges()) max_rate = std::max(max_rate, range[1]);
    if (config.operationMode == device::StreamConfigurationMode::CONSTRAINED_HIGH_SPEED_MODE) {
        // The offered ones ascend in frame rate.
        std::optional<CaptureMode> fast_mode;
        for (const auto& output : description.high_speed_outputs()) {
            if (output.size == sizes.front()) fast_mode = description.planner().PlanHighSpeed(output);
        }
        if (fast_mode.has_value() && fast_mode->size != still_mode.size) {
            fast = MakePlan(*fast_mode, sizes);
        }
    } else if (!preview_sizes.empty() && !needs_upscale) {
        const auto fast_mode = description.planner().Plan(preview_sizes, max_rate);
        if (fast_mode.has_value() &&
            fast_mode->MinFrameDurationNs() * 11 / 10 < preview.mode.MinFrameDurationNs()) {
            fast = MakePlan(*fast_mode, preview_sizes);
        }
    }
    if (stabilize) {
        // Less of the image is shown. Some more detail for zoom, if there is time.
        if (preview.image.Area() > 0) preview.image = preview.mode.size;
        if (fast.has_value() && fast->image.Area() > 0) {
            std::vector<Size> larger = preview_sizes;
            for (Size& size : larger) {
                size.width = static_cast<int32_t>(size.width * VideoStabilization::kMargin);
                size.height = static_cast<int32_t>(size.height * VideoStabilization::kMargin);
            }
            fast->image = ImageSize(fast->mode.size, larger);
        }
    }
    const bool raw = still_sizes.size() > sizes.size();
    const bool fast_stills =
            !fast.has_value() ||
            (!raw && std::all_of(sizes.begin(), sizes.end(), [&](const Size& size) {
                return fast->mode.size.Contains(size);
            }));
    if (SamePlan(preview, still) && fast_stills) return {preview, std::nullopt, fast};
    return {preview, still, fast};
}

::ndk::ScopedAStatus CameraDeviceSession::configureStreamsV2(
        const device::StreamConfiguration& config, device::ConfigureStreamsRet* result) {
    return configureStreams(config, &result->halStreams);
}

::ndk::ScopedAStatus CameraDeviceSession::constructDefaultRequestSettings(
        device::RequestTemplate type, device::CameraMetadata* settings) {
    auto metadata = BuildRequestTemplate(*description_, type);
    if (!metadata.has_value()) {
        *settings = {};
        return ToBinderStatus(Status::ILLEGAL_ARGUMENT);
    }
    *settings = metadata->ToAidl();
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus CameraDeviceSession::flush() {
    std::unique_lock<std::mutex> lock(lock_);
    if (closed_) return ::ndk::ScopedAStatus::ok();
    flushing_ = true;
    changed_.notify_all();
    changed_.wait(lock, [&] { return queue_.empty() && !busy_; });
    flushing_ = false;
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus CameraDeviceSession::getCaptureRequestMetadataQueue(
        MQDescriptor<int8_t, SynchronizedReadWrite>* queue) {
    *queue = request_queue_->dupeDesc();
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus CameraDeviceSession::getCaptureResultMetadataQueue(
        MQDescriptor<int8_t, SynchronizedReadWrite>* queue) {
    *queue = result_queue_->dupeDesc();
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus CameraDeviceSession::isReconfigurationRequired(
        const device::CameraMetadata& old_params, const device::CameraMetadata& new_params,
        bool* required) {
    // The only session parameter there may be, see PlanLens().
    const auto stabilize = [](const device::CameraMetadata& params) {
        const auto metadata = params.metadata.empty() ? std::nullopt : Metadata::FromAidl(params);
        return metadata.has_value() && metadata->GetU8(ANDROID_CONTROL_VIDEO_STABILIZATION_MODE) ==
                                               ANDROID_CONTROL_VIDEO_STABILIZATION_MODE_ON;
    };
    const auto bokeh = [](const device::CameraMetadata& params) {
        const auto metadata = params.metadata.empty() ? std::nullopt : Metadata::FromAidl(params);
        return metadata.has_value() &&
               metadata->GetU8(ANDROID_CONTROL_EXTENDED_SCENE_MODE) ==
                       ANDROID_CONTROL_EXTENDED_SCENE_MODE_BOKEH_STILL_CAPTURE;
    };
    *required = (description_->stabilization().has_value() &&
                 stabilize(old_params) != stabilize(new_params)) ||
                (description_->bokeh().has_value() && bokeh(old_params) != bokeh(new_params));
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus CameraDeviceSession::processCaptureRequest(
        const std::vector<CaptureRequest>& requests, const std::vector<device::BufferCache>& caches,
        int32_t* processed) {
    *processed = 0;
    {
        std::lock_guard<std::mutex> lock(lock_);
        if (closed_ || stopping_) return ToBinderStatus(Status::INTERNAL_ERROR);
        FreeBuffersLocked(caches);
    }

    for (const auto& request : requests) {
        PendingRequest pending;
        const Status status = Prepare(request, &pending);
        if (status != Status::OK) {
            LOG(ERROR) << name_ << ": rejected request " << request.frameNumber;
            return ToBinderStatus(status);
        }
        {
            std::lock_guard<std::mutex> lock(lock_);
            queue_.push_back(std::move(pending));
        }
        changed_.notify_all();
        ++*processed;
    }
    return ::ndk::ScopedAStatus::ok();
}

Status CameraDeviceSession::Prepare(const CaptureRequest& request, PendingRequest* pending) {
    pending->frame_number = request.frameNumber;
    if (request.inputBuffer.streamId != -1) {
        LOG(ERROR) << name_ << ": reprocessing is not supported";
        return Status::ILLEGAL_ARGUMENT;
    }
    if (request.outputBuffers.empty()) {
        LOG(ERROR) << name_ << ": request " << request.frameNumber << " without output buffers";
        return Status::ILLEGAL_ARGUMENT;
    }

    // Settings come through the queue or inline; the queue has to be read in
    // request order.
    device::CameraMetadata from_queue;
    const device::CameraMetadata* raw = &request.settings;
    if (request.fmqSettingsSize > 0) {
        from_queue.metadata.resize(static_cast<size_t>(request.fmqSettingsSize));
        if (request_queue_ == nullptr ||
            !request_queue_->read(reinterpret_cast<int8_t*>(from_queue.metadata.data()),
                                  from_queue.metadata.size())) {
            LOG(ERROR) << name_ << ": failed to read settings of request " << request.frameNumber;
            return Status::INTERNAL_ERROR;
        }
        raw = &from_queue;
    }

    std::lock_guard<std::mutex> lock(lock_);
    if (!raw->metadata.empty()) {
        auto settings = Metadata::FromAidl(*raw);
        if (!settings.has_value()) return Status::ILLEGAL_ARGUMENT;
        if (!high_speed_.empty()) settings = HighSpeedSettings(*settings, *description_);
        pending->settings = std::make_shared<const Metadata>(std::move(*settings));
    } else if (last_settings_ == nullptr) {
        LOG(ERROR) << name_ << ": first request " << request.frameNumber << " without settings";
        return Status::ILLEGAL_ARGUMENT;
    } else {
        pending->settings = last_settings_;
    }

    for (const StreamBuffer& buffer : request.outputBuffers) {
        auto stream = streams_.find(buffer.streamId);
        if (stream == streams_.end()) {
            LOG(ERROR) << name_ << ": request " << request.frameNumber << ": unknown stream "
                       << buffer.streamId;
            return Status::ILLEGAL_ARGUMENT;
        }

        auto& cache = buffer_cache_[buffer.streamId];
        auto cached = cache.find(buffer.bufferId);
        if (cached == cache.end()) {
            if (IsEmpty(buffer.buffer)) {
                LOG(ERROR) << name_ << ": unknown buffer " << buffer.bufferId << " of stream "
                           << buffer.streamId;
                return Status::ILLEGAL_ARGUMENT;
            }
            buffer_handle_t handle = buffers_->Import(buffer.buffer);
            if (handle == nullptr) return Status::INTERNAL_ERROR;
            cached = cache.emplace(buffer.bufferId, handle).first;
        }

        OutputBuffer output;
        output.stream_id = buffer.streamId;
        output.buffer_id = buffer.bufferId;
        output.stream = stream->second;
        output.handle = cached->second;
        if (!buffer.acquireFence.fds.empty() && buffer.acquireFence.fds[0].get() >= 0) {
            output.acquire_fence.reset(dup(buffer.acquireFence.fds[0].get()));
        }
        pending->outputs.push_back(std::move(output));
    }
    last_settings_ = pending->settings;
    return Status::OK;
}

void CameraDeviceSession::FreeBuffersLocked(const std::vector<device::BufferCache>& caches) {
    for (const auto& entry : caches) {
        auto stream = buffer_cache_.find(entry.streamId);
        if (stream == buffer_cache_.end()) continue;
        auto buffer = stream->second.find(entry.bufferId);
        if (buffer == stream->second.end()) continue;
        buffers_->Free(buffer->second);
        stream->second.erase(buffer);
    }
}

void CameraDeviceSession::FreeAllBuffersLocked() {
    for (auto& [stream, cache] : buffer_cache_) {
        for (auto& [id, handle] : cache) buffers_->Free(handle);
    }
    buffer_cache_.clear();
}

::ndk::ScopedAStatus CameraDeviceSession::signalStreamFlush(
        const std::vector<int32_t>& /*stream_ids*/, int32_t /*stream_config_counter*/) {
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus CameraDeviceSession::switchToOffline(
        const std::vector<int32_t>& /*streams*/, device::CameraOfflineSessionInfo* /*info*/,
        std::shared_ptr<device::ICameraOfflineSession>* session) {
    *session = nullptr;
    return ToBinderStatus(Status::OPERATION_NOT_SUPPORTED);
}

::ndk::ScopedAStatus CameraDeviceSession::repeatingRequestEnd(
        int32_t /*frame_number*/, const std::vector<int32_t>& /*stream_ids*/) {
    return ::ndk::ScopedAStatus::ok();
}

void CameraDeviceSession::Run() {
    while (true) {
        PendingRequest request;
        bool discard;
        uint8_t depth;
        {
            std::unique_lock<std::mutex> lock(lock_);
            const auto ready = [&] { return stopping_ || !queue_.empty(); };
            if ((stabilization_ != nullptr || upscaler_ != nullptr) &&
                !changed_.wait_for(lock, kStabilizationIdle, ready)) {
                lock.unlock();
                stabilization_.reset();
                upscaler_.reset();
                lock.lock();
            }
            changed_.wait(lock, ready);
            if (queue_.empty()) break;
            request = std::move(queue_.front());
            queue_.pop_front();
            busy_ = true;
            discard = flushing_ || stopping_;
            // Requests queued behind this one, plus this one.
            depth = static_cast<uint8_t>(std::min<size_t>(queue_.size() + 1, kPipelineMaxDepth));
        }

        if (discard) {
            Fail(request, ErrorCode::ERROR_REQUEST);
        } else {
            Process(request, depth);
        }

        {
            std::lock_guard<std::mutex> lock(lock_);
            busy_ = false;
        }
        changed_.notify_all();
    }
    stabilization_.reset();
    upscaler_.reset();
}

void CameraDeviceSession::Process(PendingRequest& request, uint8_t pipeline_depth) {
    if (device_lost_) {
        Fail(request, ErrorCode::ERROR_REQUEST);
        return;
    }

    const std::shared_ptr<const Metadata> settings = WithFaceRegions(request.settings);
    SelectLens(*settings);
    if (lens_ == nullptr) {
        LoseDevice();
        Fail(request, ErrorCode::ERROR_REQUEST);
        return;
    }
    RequestSettings parsed = LensSettings(*settings, lens_index_);
    parsed.region = Shifted(parsed.region, view_shift_, camera().active_array());
    if (parsed.stabilize) {
        upscaler_.reset();
        parsed.stabilize = std::any_of(request.outputs.begin(), request.outputs.end(),
                                       [](const OutputBuffer& output) {
                                           return IsVideo(output.stream.format);
                                       }) &&
                           CanStabilize();
    } else {
        stabilization_.reset();
    }
    const FlashControl::Plan flash = flash_control_.Begin(
            parsed, NowNs(),
            !description_->has_isp() || capture().exposure().ae_settled);
    const bool strobe =
            flash.lit && !flash.keep_lit && description_->has_isp() && flash_->CanStrobe();
    if (strobe && !unlit_.has_value() && parsed.ae_mode != ANDROID_CONTROL_AE_MODE_OFF) {
        unlit_ = MeterLight(parsed, 0);
    }
    LightFlash(flash.lit);
    const auto outputs = [&](PixelFormat format) {
        return std::count_if(
                request.outputs.begin(), request.outputs.end(),
                [&](const OutputBuffer& output) { return output.stream.format == format; });
    };
    const bool raw = outputs(PixelFormat::RAW16) > 0;
    const bool raw_only =
            outputs(PixelFormat::RAW16) == static_cast<ptrdiff_t>(request.outputs.size());
    const bool still = raw || outputs(PixelFormat::BLOB) > 0;
    const bool bokeh_request =
            parsed.bokeh && still && !raw_only && !parsed.black &&
            outputs(PixelFormat::BLOB) > 0 && description_->bokeh().has_value() &&
            description_->lenses() == nullptr &&
            std::any_of(request.outputs.begin(), request.outputs.end(), [&](const OutputBuffer& o) {
                return o.stream.format == PixelFormat::BLOB &&
                       o.stream.size.width <= description_->bokeh()->max_size.width &&
                       o.stream.size.height <= description_->bokeh()->max_size.height;
            });
    bokeh_aux_ready_ = false;
    if (bokeh_session_ || bokeh_request) EnsureBokehLens();
    std::future<::android::base::Result<int64_t>> bokeh_future;
    if (bokeh_request && bokeh_lens_ != nullptr) {
        const bool warmup = !std::exchange(bokeh_lens_warm_, true);
        bokeh_future = std::async(std::launch::async, [&]() -> ::android::base::Result<int64_t> {
            Metadata depth_meta;
            depth_meta.SetU8(ANDROID_CONTROL_MODE, ANDROID_CONTROL_MODE_AUTO);
            depth_meta.SetU8(ANDROID_CONTROL_AE_MODE, ANDROID_CONTROL_AE_MODE_ON);
            depth_meta.SetU8(ANDROID_CONTROL_AWB_MODE, ANDROID_CONTROL_AWB_MODE_AUTO);
            const RequestSettings depth_settings =
                    ParseSettings(depth_meta, bokeh_lens_->description());
            CaptureStream& stream = bokeh_lens_->stream();
            const int tries = warmup ? 5 : 1;
            ::android::base::Result<int64_t> last;
            for (int i = 0; i < tries; ++i) {
                auto prepared = stream.Prepare(depth_settings, false);
                if (!prepared.ok()) return prepared.error();
                last = stream.Capture(&bokeh_aux_frame_);
                if (!last.ok()) return last.error();
            }
            return last;
        });
    }
    // Streams of single lenses.
    const auto from = [&](std::optional<size_t> lens) {
        return lens.has_value() &&
               std::any_of(request.outputs.begin(), request.outputs.end(),
                           [&](const OutputBuffer& output) { return output.stream.lens == lens; });
    };
    const bool own_images = from(lens_index_) && description_->lenses() != nullptr;
    const bool partner_images = from(partner_index_);
    RequestSettings partner_settings;
    std::future<::android::base::Result<int64_t>> partner;
    if (partner_images) {
        partner_settings = PhysicalSettings(*request.settings, *partner_index_);
        partner = std::async(std::launch::async,
                             [&]() -> ::android::base::Result<int64_t> {
                                 if (partner_ == nullptr) {
                                     return ::android::base::Error(ENODEV) << "no second lens";
                                 }
                                 CaptureStream& stream = partner_->stream();
                                 auto prepared = stream.Prepare(partner_settings, still);
                                 if (!prepared.ok()) return prepared.error();
                                 return stream.Capture(&partner_frame_);
                             });
    }
    RequestSettings capture_settings = parsed;
    const Size array = camera().active_array();
    // Of which the logical camera may only show a part.
    if (own_images) capture_settings.region = {0, 0, array.width, array.height};
    ::android::base::Result<int64_t> captured =
            CaptureImage(capture_settings, strobe, still, raw, raw_only,
                         std::max(flash.not_before_ns, std::exchange(takeover_ns_, 0)));
    int64_t partner_timestamp = 0;
    if (partner.valid()) {
        const auto result = partner.get();
        if (result.ok()) {
            partner_timestamp = *result;
        } else if (captured.ok()) {
            captured = result.error();
        }
    }
    if (bokeh_future.valid()) {
        const auto result = bokeh_future.get();
        if (result.ok()) {
            bokeh_aux_ready_ = true;
        } else {
            LOG(WARNING) << name_ << ": bokeh depth capture failed: " << result.error().message();
        }
    }
    if (flash.lit && !flash.keep_lit) {
        // Fired for this frame only.
        LightFlash(false);
        flash_control_.Unlit();
    }
    if (!captured.ok()) {
        LOG(ERROR) << name_ << ": request " << request.frame_number << ": "
                   << captured.error().message();
        if (captured.error().code().value() == ENODEV) {
            LoseDevice();
        }
        Fail(request, ErrorCode::ERROR_REQUEST);
        return;
    }
    const int64_t timestamp = *captured;
    last_frame_ns_ = NowNs() - (NowNs(CLOCK_BOOTTIME) - timestamp);
    const ExposureState& exposed = capture().exposure();
    if (!strobe && HasCurrentLight()) (flash_lit_ ? lit_ : unlit_) = capture().measurement();
    if (exposed.valid && exposed.exposure_time_ns.has_value() && exposed.sensitivity.has_value()) {
        if (flash_control_.WantsBrightness(parsed) && exposed.ae_settled && HasCurrentLight()) {
            flash_control_.SetExposure(
                    *exposed.exposure_time_ns,
                    *exposed.sensitivity * exposed.post_raw_sensitivity_boost / 100.0 /
                            std::exp2(parsed.ae_compensation * 0.5));
        }
    } else if (!raw_only && flash_control_.WantsBrightness(parsed)) {
        flash_control_.SetBrightness(MeanLuma(frame_));
    }

    NotifyMsg shutter;
    shutter.set<NotifyMsg::Tag::shutter>(ShutterMsg{.frameNumber = request.frame_number,
                                                    .timestamp = timestamp,
                                                    .readoutTimestamp = timestamp});
    Notify({shutter});

    // Camera privacy: every output of the request is black.
    if (parsed.black) {
        if (!raw_only) FillBlack(&frame_);
        if (partner_images) FillBlack(&partner_frame_);
        if (raw) {
            std::fill(raw_frame_.samples.begin(), raw_frame_.samples.end(),
                      static_cast<uint16_t>(description_->raw_output()->black_level));
        }
    }

    Metadata metadata = BuildResult(*request.settings, parsed, timestamp, pipeline_depth);
    metadata.SetU8(ANDROID_CONTROL_AE_STATE, flash.ae_state);
    metadata.SetU8(ANDROID_FLASH_STATE, flash.flash_state);
    AddLensMetadata(*lens_, parsed, &metadata);
    if (description_->raw_output().has_value()) AddRawMetadata(capture().exposure(), &metadata);
    if (const auto& lenses = description_->lenses(); lenses != nullptr) {
        const std::string& id = (*lenses)[lens_index_].id;
        std::vector<uint8_t> bytes(id.begin(), id.end());
        bytes.push_back(0);
        metadata.Set(ANDROID_LOGICAL_MULTI_CAMERA_ACTIVE_PHYSICAL_ID, bytes);
        metadata.SetFloat(ANDROID_LENS_FOCAL_LENGTH, camera().focal_length());
        metadata.SetFloat(ANDROID_LENS_APERTURE, camera().aperture());
    }

    if (!raw_only) {
        if (previous_view_.has_value()) {
            parsed.region = AlignView(*request.settings, parsed.region);
        }
        last_region_ = parsed.region;
        view_shift_ = {view_shift_.x * kViewShiftDecay, view_shift_.y * kViewShiftDecay};
    }
    const Rect region = raw_only ? Rect{} : capture().MapRegion(parsed.region);
    if ((parsed.face_detection || parsed.face_priority) && !raw_only && !still && !parsed.black) {
        if (face_detector_ == nullptr) {
            face_detector_ = std::make_unique<FaceDetector>(
                    description_->characteristics().GetI32(ANDROID_SENSOR_ORIENTATION).value_or(0));
        }
        face_detector_->Submit(frame_, region, parsed.view, NowNs());
    }
    if (parsed.face_detection) AddFaceMetadata(parsed, &metadata);
    const Rect full_region = own_images ? capture().MapRegion(capture_settings.region) : Rect{};
    const Rect partner_region =
            partner_images ? partner_->stream().MapRegion(partner_settings.region) : Rect{};
    CaptureResult result;
    result.frameNumber = request.frame_number;
    result.inputBuffer.streamId = -1;
    result.partialResult = 1;
    const auto add_physical = [&](SessionLens& lens, size_t index, int64_t frame_timestamp) {
        const RequestSettings settings = PhysicalSettings(*request.settings, index);
        Metadata own = BuildResult(*request.settings, settings, frame_timestamp, pipeline_depth);
        AddLensMetadata(lens, settings, &own);
        own.SetFloat(ANDROID_LENS_FOCAL_LENGTH, lens.description().focal_length());
        own.SetFloat(ANDROID_LENS_APERTURE, lens.description().aperture());
        own.Erase(ANDROID_CONTROL_AE_REGIONS);
        own.Erase(ANDROID_CONTROL_AF_REGIONS);
        own.SetU8(ANDROID_STATISTICS_FACE_DETECT_MODE, ANDROID_STATISTICS_FACE_DETECT_MODE_OFF);
        device::PhysicalCameraMetadata physical;
        physical.fmqMetadataSize = 0;
        physical.physicalCameraId = (*description_->lenses())[index].id;
        physical.metadata = own.ToAidl();
        result.physicalCameraMetadata.push_back(std::move(physical));
    };
    if (own_images) add_physical(*lens_, lens_index_, timestamp);
    if (partner_images) add_physical(*partner_, *partner_index_, partner_timestamp);
    std::set<const OutputBuffer*> stabilized;
    if (parsed.stabilize) {
        stabilized = WriteStabilized(request, region, timestamp);
    } else if (!raw_only && !parsed.black &&
               std::any_of(request.outputs.begin(), request.outputs.end(),
                           [&](const OutputBuffer& output) {
                               if (!IsVideo(output.stream.format) || output.stream.lens.has_value()) {
                                   return false;
                               }
                               const Rect crop = CenterCropToAspect(region, output.stream.size);
                               return output.stream.size.width > crop.width ||
                                      output.stream.size.height > crop.height;
                           }) &&
               CanUpscale()) {
        stabilized = WriteUpscaled(request, region);
    }
    const Rect video_region = parsed.stabilize ? VideoStabilization::Shown(region) : region;
    std::vector<NotifyMsg> errors;
    for (auto& output : request.outputs) {
        const bool from_partner = output.stream.lens.has_value() &&
                                  output.stream.lens == partner_index_;
        const Rect& shown = output.stream.lens.has_value()  ? full_region
                            : IsVideo(output.stream.format) ? video_region
                                                            : region;
        const bool ok = stabilized.count(&output) != 0 ||
                        (from_partner
                                 ? WriteOutput(output, partner_frame_, partner_region, metadata)
                                 : WriteOutput(output, frame_, shown, metadata,
                                               bokeh_request && output.stream.format == PixelFormat::BLOB,
                                               &parsed));
        if (!ok) {
            NotifyMsg error;
            error.set<NotifyMsg::Tag::error>(ErrorMsg{.frameNumber = request.frame_number,
                                                      .errorStreamId = output.stream_id,
                                                      .errorCode = ErrorCode::ERROR_BUFFER});
            errors.push_back(std::move(error));
        }
        result.outputBuffers.push_back(ReturnBuffer(output, ok));
    }
    if (!errors.empty()) Notify(errors);

    SendResult(std::move(result), &metadata);
}

void CameraDeviceSession::LoseDevice() {
    // It is gone for good.
    device_lost_ = true;
    NotifyMsg message;
    message.set<NotifyMsg::Tag::error>(ErrorMsg{
            .frameNumber = 0, .errorStreamId = -1, .errorCode = ErrorCode::ERROR_DEVICE});
    Notify({message});
}

const std::shared_ptr<const CameraDescription>& CameraDeviceSession::LensDescription(
        size_t lens) const {
    return (*description_->lenses())[lens].description;
}

RequestSettings CameraDeviceSession::LensSettings(const Metadata& settings, size_t lens) const {
    const RequestSettings logical = ParseSettings(settings, *description_, high_speed_);
    const auto& lenses = description_->lenses();
    if (lenses == nullptr) return logical;
    RequestSettings parsed =
            ParseSettings(lenses->SettingsFor(settings, lens), *LensDescription(lens));
    parsed.view = logical.view;
    parsed.result_crop_region = logical.result_crop_region;
    parsed.result_zoom_ratio = logical.result_zoom_ratio;
    parsed.stabilize = logical.stabilize;
    if (!parsed.ae_region.has_value()) {
        // All lenses meter what is shown, or the brightness changes with them.
        parsed.ae_region = parsed.region;
        parsed.ae_region_only = true;
    }
    return parsed;
}

RequestSettings CameraDeviceSession::PhysicalSettings(const Metadata& settings,
                                                      size_t lens) const {
    Metadata full = settings;
    full.SetFloat(ANDROID_CONTROL_ZOOM_RATIO, 1.0f);
    // Those are in terms of the logical camera.
    full.Erase(ANDROID_SCALER_CROP_REGION);
    full.Erase(ANDROID_CONTROL_AE_REGIONS);
    full.Erase(ANDROID_CONTROL_AF_REGIONS);
    RequestSettings parsed = ParseSettings(full, *LensDescription(lens));
    parsed.stabilize = false;
    return parsed;
}

void CameraDeviceSession::SelectLens(const Metadata& settings) {
    const auto& lenses = description_->lenses();
    if (lenses == nullptr || lens_ == nullptr) return;
    const float zoom = lenses->Zoom(settings);
    const size_t wanted = pinned_lens_.value_or(lenses->Choose(zoom));

    if (std::exchange(first_request_, false) && wanted != lens_index_) {
        OpenLens(wanted);
        if (lens_ == nullptr) return;
    }
    if (partner_index_.has_value() && partner_ == nullptr) {
        auto opened = SessionLens::Open(LensDescription(*partner_index_), open_, pipelines_,
                                        /*yields=*/false);
        if (opened.ok()) {
            partner_ = std::move(*opened);
            partner_->Configure(plans_[*partner_index_]);
        } else {
            LOG(ERROR) << name_ << ": " << opened.error().message();
        }
    }

    if (standby_ != nullptr && (standby_->Failed() || standby_->Wanted())) {
        standby_.reset();
        standby_after_ns_ = NowNs() + kStandbyRetryNs;
    } else if (standby_ == nullptr && lens_->Wanted() && lens_index_ != lenses->main()) {
        // Another camera can be opened next to the main lens.
        LOG(INFO) << name_ << ": makes room for another camera";
        OpenLens(lenses->main());
        if (lens_ == nullptr) return;
        standby_after_ns_ = NowNs() + kStandbyRetryNs;
    }
    if (pinned_lens_.has_value()) return;

    const bool flash_busy = flash_lit_ && settings.GetU8(ANDROID_FLASH_MODE) !=
                                                  ANDROID_FLASH_MODE_TORCH;
    if (standby_ != nullptr && standby_index_ == wanted && !flash_busy) {
        if (standby_->Finished()) {
            TakeOver(settings);
        } else if (standby_->Ready()) {
            standby_->Finish();
        }
    }

    if (standby_ == nullptr && NowNs() < standby_after_ns_) return;
    const size_t next = lenses->Standby(
            zoom, lens_index_,
            standby_ != nullptr ? std::optional<size_t>(standby_index_) : std::nullopt);
    if (standby_ == nullptr || next != standby_index_) {
        StartStandby(next, settings, nullptr);
    } else if (standby_->Finished() && next != wanted) {
        // It was about to take over, but is not needed any more.
        if (auto lens = standby_->Take()) StartStandby(next, settings, std::move(lens));
    } else {
        standby_->Update(LensSettings(settings, standby_index_));
    }
}

void CameraDeviceSession::OpenLens(size_t lens) {
    LOG(INFO) << name_ << ": opens camera " << (*description_->lenses())[lens].id;
    standby_.reset();
    const auto open = [&](size_t index) {
        auto opened =
                SessionLens::Open(LensDescription(index), open_, pipelines_, /*yields=*/true);
        if (!opened.ok()) {
            LOG(WARNING) << name_ << ": " << opened.error().message();
            return false;
        }
        lens_ = std::move(*opened);
        lens_index_ = index;
        lens_->Configure(plans_[index]);
        return true;
    };
    unlit_.reset();
    lit_.reset();
    takeover_ns_ = last_frame_ns_ + kTakeOverGapNs;
    // Paths are limited: the one of the lens in use may be needed.
    if (open(lens)) return;
    const size_t previous = lens_index_;
    lens_.reset();
    if (!open(lens)) open(previous);
}

void CameraDeviceSession::StartStandby(size_t lens, const Metadata& settings,
                                       std::unique_ptr<SessionLens> opened) {
    // std::function wants something it can copy.
    const auto previous = std::make_shared<std::unique_ptr<StandbyLens>>(std::move(standby_));
    const auto handed = std::make_shared<std::unique_ptr<SessionLens>>(std::move(opened));
    auto opener = [this, previous, handed, plan = plans_[lens],
                   description = LensDescription(lens)]()
            -> ::android::base::Result<std::unique_ptr<SessionLens>> {
        // Its path may be needed.
        previous->reset();
        if (*handed != nullptr) return std::move(*handed);
        auto opened = SessionLens::Open(description, open_, pipelines_, /*yields=*/true);
        if (opened.ok()) (*opened)->Configure(plan);
        return opened;
    };
    standby_index_ = lens;
    standby_ = std::make_unique<StandbyLens>(std::move(opener), LensSettings(settings, lens));
}

void CameraDeviceSession::TakeOver(const Metadata& settings) {
    auto next = standby_->Take();
    if (next == nullptr) return;
    LOG(INFO) << name_ << ": camera " << (*description_->lenses())[standby_index_].id
              << " takes over from " << (*description_->lenses())[lens_index_].id;
    previous_view_ = SketchView(frame_, capture().MapRegion(last_region_));
    previous_index_ = lens_index_;
    view_shift_ = {};
    std::swap(lens_, next);
    const size_t previous = std::exchange(lens_index_, standby_index_);
    standby_.reset();
    StartStandby(previous, settings, std::move(next));
    // What the flash does was measured with the other one.
    unlit_.reset();
    lit_.reset();
    takeover_ns_ = last_frame_ns_ + kTakeOverGapNs;
}

Rect CameraDeviceSession::AlignView(const Metadata& settings, const Rect& region) {
    const auto shift =
            MatchViews(*previous_view_, SketchView(frame_, capture().MapRegion(region)));
    previous_view_.reset();
    if (!shift.has_value()) {
        LOG(INFO) << name_ << ": the images of the two cameras do not match";
        return region;
    }
    const auto& lenses = *description_->lenses();
    const float zoom = lenses.Zoom(settings);
    LOG(INFO) << name_ << ": the image moved by " << shift->x << ", " << shift->y
              << " at zoom ratio " << zoom;
    lenses.Align(previous_index_, lens_index_, zoom, shift->x, shift->y);
    // Which may have moved the field of view already.
    const Rect aligned = LensSettings(settings, lens_index_).region;
    view_shift_ = {shift->x - static_cast<double>(aligned.x - region.x) / region.width,
                   shift->y - static_cast<double>(aligned.y - region.y) / region.height};
    return Shifted(aligned, view_shift_, camera().active_array());
}

std::shared_ptr<const Metadata> CameraDeviceSession::WithFaceRegions(
        std::shared_ptr<const Metadata> settings) {
    if (face_detector_ == nullptr) return settings;
    const RequestSettings parsed = ParseSettings(*settings, *description_, high_speed_);
    if (!parsed.face_priority) return settings;
    const auto& face = priority_face_.Update(face_detector_->Faces(NowNs()));
    if (!face.has_value()) return settings;
    const auto& crop = parsed.result_crop_region;
    const auto rect =
            FaceRectangle(*face, parsed.view, {crop[0], crop[1], crop[2], crop[3]});
    if (!rect.has_value()) return settings;
    auto result = std::make_shared<Metadata>(*settings);
    for (const uint32_t tag : {ANDROID_CONTROL_AE_REGIONS, ANDROID_CONTROL_AF_REGIONS}) {
        const auto regions = settings->GetI32s(tag);
        if (regions.size() >= 5 && regions[4] > 0) continue;
        result->Set(tag, std::vector<int32_t>{rect->x, rect->y, rect->x + rect->width,
                                              rect->y + rect->height, 1000});
    }
    return result;
}

void CameraDeviceSession::AddFaceMetadata(const RequestSettings& settings, Metadata* metadata) {
    std::vector<int32_t> rectangles;
    std::vector<uint8_t> scores;
    const auto& crop = settings.result_crop_region;
    const auto faces = face_detector_ != nullptr && !settings.black
                               ? face_detector_->Faces(NowNs())
                               : std::vector<Face>{};
    for (const Face& face : faces) {
        const auto rect =
                FaceRectangle(face, settings.view, {crop[0], crop[1], crop[2], crop[3]});
        if (!rect.has_value()) continue;
        rectangles.insert(rectangles.end(), {rect->x, rect->y, rect->x + rect->width,
                                             rect->y + rect->height});
        scores.push_back(static_cast<uint8_t>(face.score));
    }
    metadata->Set(ANDROID_STATISTICS_FACE_RECTANGLES, rectangles);
    metadata->Set(ANDROID_STATISTICS_FACE_SCORES, scores);
}

uint8_t CameraDeviceSession::FixedFocusState(const RequestSettings& settings) {
    if (settings.af_trigger == ANDROID_CONTROL_AF_TRIGGER_START) fixed_focus_locked_ = true;
    if (settings.af_trigger == ANDROID_CONTROL_AF_TRIGGER_CANCEL ||
        settings.af_mode == ANDROID_CONTROL_AF_MODE_OFF) {
        fixed_focus_locked_ = false;
    }
    if (fixed_focus_locked_) return ANDROID_CONTROL_AF_STATE_FOCUSED_LOCKED;
    return settings.af_mode == ANDROID_CONTROL_AF_MODE_CONTINUOUS_VIDEO ||
                           settings.af_mode == ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE
                   ? ANDROID_CONTROL_AF_STATE_PASSIVE_FOCUSED
                   : ANDROID_CONTROL_AF_STATE_INACTIVE;
}

void CameraDeviceSession::AddLensMetadata(SessionLens& lens, const RequestSettings& settings,
                                          Metadata* metadata) {
    const CameraDescription& camera = lens.description();
    const CaptureStream& stream = lens.stream();
    if (camera.has_isp()) {
        const ExposureState& exp = stream.exposure();
        if (settings.awb_mode == ANDROID_CONTROL_AWB_MODE_AUTO && !settings.awb_lock &&
            !exp.awb_settled) {
            metadata->SetU8(ANDROID_CONTROL_AWB_STATE, ANDROID_CONTROL_AWB_STATE_SEARCHING);
        }
        metadata->SetU8(ANDROID_CONTROL_LOW_LIGHT_BOOST_STATE,
                        exp.low_light_boost_active
                                ? ANDROID_CONTROL_LOW_LIGHT_BOOST_STATE_ACTIVE
                                : ANDROID_CONTROL_LOW_LIGHT_BOOST_STATE_INACTIVE);
        metadata->SetI32(ANDROID_CONTROL_POST_RAW_SENSITIVITY_BOOST,
                        exp.valid ? exp.post_raw_sensitivity_boost : 100);
        if (const auto range = camera.exposure_time_range()) {
            const int64_t exposure_ns =
                    exp.exposure_time_ns.has_value()
                            ? std::clamp(*exp.exposure_time_ns, (*range)[0], (*range)[1])
                            : (*range)[0];
            metadata->SetI64(ANDROID_SENSOR_EXPOSURE_TIME, exposure_ns);
        }
        if (const auto range = camera.sensitivity_range()) {
            const int32_t iso = exp.sensitivity.has_value()
                                        ? std::clamp(*exp.sensitivity, (*range)[0], (*range)[1])
                                        : CameraDescription::kBaseIso;
            metadata->SetI32(ANDROID_SENSOR_SENSITIVITY, iso);
        }
        if (camera.has_manual_exposure()) {
            if (exp.frame_duration_ns.has_value()) {
                metadata->SetI64(ANDROID_SENSOR_FRAME_DURATION, *exp.frame_duration_ns);
            }
        }
    }
    if (camera.post_processing().has_value() && stream.exposure().valid) {
        AddPostProcessingMetadata(camera, stream.exposure(), settings, metadata);
    }
    if (description_->has_lens()) {
        const FocusState& af = stream.focus();
        const uint8_t fixed_state = FixedFocusState(settings);
        metadata->SetU8(ANDROID_CONTROL_AF_STATE, camera.has_lens() ? af.state : fixed_state);
        metadata->SetU8(ANDROID_LENS_STATE,
                        af.moving ? ANDROID_LENS_STATE_MOVING : ANDROID_LENS_STATE_STATIONARY);
        metadata->SetFloat(ANDROID_LENS_FOCUS_DISTANCE, af.distance);
    }
}

void CameraDeviceSession::AddPostProcessingMetadata(const CameraDescription& camera,
                                                    const ExposureState& exposure,
                                                    const RequestSettings& settings,
                                                    Metadata* metadata) {
    const auto& defaults = *camera.post_processing();
    const IspLook& look = exposure.look;
    metadata->Set(
            ANDROID_COLOR_CORRECTION_GAINS,
            std::vector<float>{static_cast<float>(exposure.red_gain * look.wb_scale[0]), 1.0f,
                               1.0f, static_cast<float>(exposure.blue_gain * look.wb_scale[1])});
    // Keeps the fractions of the request when they apply.
    if (!look.ccm.has_value() || look.ccm != settings.look.ccm) {
        metadata->Set(ANDROID_COLOR_CORRECTION_TRANSFORM,
                      ToRationals(look.ccm.value_or(defaults.ccm)));
    }
    constexpr uint32_t kCurves[] = {ANDROID_TONEMAP_CURVE_RED, ANDROID_TONEMAP_CURVE_GREEN,
                                    ANDROID_TONEMAP_CURVE_BLUE};
    std::vector<float> curve = defaults.tone_curve;
    if (exposure.shadow_lift > 1.0) {
        curve = SampleToneCurve([&](double linear) {
            return ToneCurve(linear * LiftGain(linear, exposure.shadow_lift), 0.0,
                             defaults.tone_curve);
        });
    }
    for (size_t i = 0; i < std::size(kCurves); ++i) {
        metadata->Set(kCurves[i], look.curves[i].empty() ? curve : look.curves[i]);
    }
}

void CameraDeviceSession::AddRawMetadata(const ExposureState& exposure, Metadata* metadata) const {
    const auto& raw = *description_->raw_output();
    // The raw colour of what white balance takes for neutral.
    const auto neutral = [](double gain) {
        return camera_metadata_rational_t{
                static_cast<int32_t>(std::lround(10'000 / std::max(gain, 0.01))), 10'000};
    };
    metadata->Set(ANDROID_SENSOR_NEUTRAL_COLOR_POINT,
                  std::vector<camera_metadata_rational_t>{neutral(exposure.red_gain),
                                                          {10'000, 10'000},
                                                          neutral(exposure.blue_gain)});
    metadata->SetFloat(ANDROID_SENSOR_GREEN_SPLIT, 1.0f);
    const double gain = std::max(exposure.analogue_gain, 1.0);
    // Rounding to whole numbers adds a twelfth of one.
    const double range = (1 << raw.format.bits) - 1 - raw.black_level;
    const double read = raw.noise.read * gain * gain + 1.0 / (12.0 * range * range);
    std::vector<double> noise;
    for (int channel = 0; channel < 4; ++channel) {
        noise.insert(noise.end(), {raw.noise.shot * gain, read});
    }
    metadata->Set(ANDROID_SENSOR_NOISE_PROFILE, noise);
    if (!raw.shading_map.empty() &&
        metadata->GetU8(ANDROID_STATISTICS_LENS_SHADING_MAP_MODE) ==
                ANDROID_STATISTICS_LENS_SHADING_MAP_MODE_ON) {
        metadata->Set(ANDROID_STATISTICS_LENS_SHADING_MAP,
                      exposure.look.shading ? raw.shading_map
                                            : std::vector<float>(raw.shading_map.size(), 1.0f));
    }
}

void CameraDeviceSession::LightFlash(bool lit) {
    if (flash_ == nullptr || lit == flash_lit_) return;
    flash_->SetLit(lit);
    flash_lit_ = lit;
    flash_changed_ns_ = NowNs();
    if (lit) lit_.reset();
}

bool CameraDeviceSession::HasCurrentLight() const {
    const auto& measurement = capture().measurement();
    return measurement.has_value() && measurement->exposed_ns > flash_changed_ns_;
}

std::optional<Measurement> CameraDeviceSession::MeterLight(const RequestSettings& settings,
                                                           int64_t until_ns) {
    RequestSettings metering = settings;
    metering.high_quality_still = false;
    const int64_t start_ns = NowNs();
    std::optional<Measurement> measurement;
    while (NowNs() - start_ns < kMaxMeterNs) {
        if (auto prepared = capture().Prepare(metering); !prepared.ok()) break;
        if (!capture().Capture(&frame_).ok()) break;
        if (!HasCurrentLight()) continue;
        measurement = capture().measurement();
        if (capture().exposure().ae_settled && NowNs() >= until_ns) break;
    }
    return measurement;
}

::android::base::Result<int64_t> CameraDeviceSession::CaptureImage(const RequestSettings& settings,
                                                                   bool strobe, bool still,
                                                                   bool raw, bool raw_only,
                                                                   int64_t not_before_ns) {
    I420Image* const image = raw_only ? nullptr : &frame_;
    RawImage* const raw_image = raw ? &raw_frame_ : nullptr;
    if (!strobe) {
        if (auto prepared = capture().Prepare(settings, still, raw); !prepared.ok()) {
            return prepared.error();
        }
        return capture().Capture(image, {.not_before_ns = not_before_ns}, raw_image);
    }

    if (settings.ae_mode == ANDROID_CONTROL_AE_MODE_OFF) {
        capture().BeginFlash(std::nullopt, std::nullopt);
    } else {
        // The pre-flash may have done this already.
        if (!lit_.has_value() || !capture().exposure().ae_settled || NowNs() < not_before_ns) {
            lit_ = MeterLight(settings, not_before_ns);
        }
        capture().BeginFlash(unlit_, lit_);
    }
    ::android::base::Result<int64_t> captured = [&]() -> ::android::base::Result<int64_t> {
        if (auto prepared = capture().Prepare(settings, still, raw); !prepared.ok()) {
            return prepared.error();
        }
        FrameLight light;
        if (flash_->Strobe(kStrobeLimit)) {
            light.exposed_after_ns = NowNs();
        } else {
            flash_->SetLit(true);
            light.not_before_ns = NowNs() + FlashControl::kSettleNs;
        }
        // The frame takes time to process.
        light.exposed = [this] { LightFlash(false); };
        return capture().Capture(image, light, raw_image);
    }();
    LightFlash(false);
    capture().EndFlash();
    return captured;
}

bool CameraDeviceSession::WaitForBuffer(OutputBuffer& output) {
    if (output.acquire_fence.get() < 0) return true;
    if (sync_wait(output.acquire_fence.get(), kAcquireFenceTimeoutMs) != 0) {
        PLOG(ERROR) << name_ << ": buffer " << output.buffer_id << " of stream " << output.stream_id
                    << " not released in time";
        return false;
    }
    output.acquire_fence.reset();
    return true;
}

bool CameraDeviceSession::CanStabilize() {
    if (stabilization_ != nullptr && !stabilization_->working()) {
        stabilization_.reset();
        stabilization_failed_ = true;
    }
    if (stabilization_failed_) return false;
    if (stabilization_ == nullptr) {
        stabilization_ = VideoStabilization::Create(*description_);
        stabilization_failed_ = stabilization_ == nullptr;
    } else if (buffers_changed_) {
        stabilization_->ReleaseTargets();
    }
    buffers_changed_ = false;
    return stabilization_ != nullptr;
}

bool CameraDeviceSession::CanUpscale() {
    if (upscaler_failed_) return false;
    if (upscaler_ == nullptr) {
        upscaler_ = GlWarper::Create();
        upscaler_failed_ = upscaler_ == nullptr;
    } else if (buffers_changed_) {
        upscaler_->ReleaseTargets();
    }
    buffers_changed_ = false;
    return upscaler_ != nullptr;
}

std::set<const CameraDeviceSession::OutputBuffer*> CameraDeviceSession::WriteUpscaled(
        PendingRequest& request, const Rect& region) {
    std::vector<OutputBuffer*> buffers;
    std::vector<DmaBufYuv> targets;
    std::vector<Rect> crops;
    std::vector<size_t> image_slots;
    stabilized_.resize(request.outputs.size());
    for (OutputBuffer& buffer : request.outputs) {
        if (!IsVideo(buffer.stream.format) || buffer.stream.lens.has_value() ||
            !WaitForBuffer(buffer)) {
            continue;
        }
        const Rect crop = CenterCropToAspect(region, buffer.stream.size);
        const bool upscaled = buffer.stream.size.width > crop.width ||
                              buffer.stream.size.height > crop.height;
        std::optional<DmaBufYuv> target;
        if (buffer.stream.format == PixelFormat::YCBCR_420_888) {
            target = buffers_->Describe(buffer.handle, buffer.stream.size);
        }
        if (!target.has_value() && !upscaled) continue;
        buffers.push_back(&buffer);
        targets.push_back(target.value_or(DmaBufYuv{}));
        crops.push_back(crop);
        image_slots.push_back(target.has_value() ? request.outputs.size() : buffers.size() - 1);
    }
    std::set<const OutputBuffer*> done;
    if (buffers.empty()) return done;
    if (!upscaler_->SetImage(frame_)) {
        LOG(ERROR) << name_ << ": GPU upscale failed to upload image";
        upscaler_.reset();
        upscaler_failed_ = true;
        return done;
    }
    bool drawn = true;
    for (size_t i = 0; i < buffers.size(); ++i) {
        const WarpMesh mesh = GlWarper::CropMesh(frame_.size(), crops[i]);
        const bool ok = image_slots[i] == request.outputs.size()
                                ? upscaler_->Draw(mesh, targets[i])
                                : upscaler_->Draw(mesh, buffers[i]->stream.size,
                                                  &stabilized_[image_slots[i]]);
        drawn &= ok;
    }
    ::android::base::unique_fd fence;
    if (!upscaler_->Finish(&fence) || !drawn) {
        LOG(ERROR) << name_ << ": GPU upscale failed to draw";
        if (fence.get() >= 0) sync_wait(fence.get(), kAcquireFenceTimeoutMs);
        upscaler_.reset();
        upscaler_failed_ = true;
        return done;
    }
    for (size_t i = 0; i < buffers.size(); ++i) {
        if (image_slots[i] == request.outputs.size()) {
            if (fence.get() >= 0) {
                buffers[i]->acquire_fence.reset(fcntl(fence.get(), F_DUPFD_CLOEXEC, 0));
                if (buffers[i]->acquire_fence.get() < 0) {
                    sync_wait(fence.get(), kAcquireFenceTimeoutMs);
                }
            }
        } else {
            I420Image& img = stabilized_[image_slots[i]];
            img.full_range = frame_.full_range;
            const Rect all = {0, 0, buffers[i]->stream.size.width, buffers[i]->stream.size.height};
            if (!WriteOutput(*buffers[i], img, all, {})) continue;
        }
        done.insert(buffers[i]);
    }
    return done;
}

std::set<const CameraDeviceSession::OutputBuffer*> CameraDeviceSession::WriteStabilized(
        PendingRequest& request, const Rect& region, int64_t timestamp) {
    std::vector<OutputBuffer*> buffers;
    std::vector<VideoStabilization::Output> outputs;
    stabilized_.resize(request.outputs.size());
    for (OutputBuffer& buffer : request.outputs) {
        if (!IsVideo(buffer.stream.format) || !WaitForBuffer(buffer)) continue;
        VideoStabilization::Output output = {.size = buffer.stream.size};
        if (buffer.stream.format == PixelFormat::YCBCR_420_888) {
            output.target = buffers_->Describe(buffer.handle, output.size);
        }
        if (!output.target.has_value()) output.image = &stabilized_[buffers.size()];
        buffers.push_back(&buffer);
        outputs.push_back(std::move(output));
    }
    stabilization_->Warp(frame_, capture().Geometry(), timestamp,
                         capture().exposure().exposure_time_ns.value_or(0), region, &outputs);
    std::set<const OutputBuffer*> done;
    for (size_t i = 0; i < buffers.size(); ++i) {
        VideoStabilization::Output& output = outputs[i];
        if (!output.done) continue;
        // Goes back with the buffer.
        buffers[i]->acquire_fence = std::move(output.fence);
        if (output.image != nullptr) {
            output.image->full_range = frame_.full_range;
            const Rect all = {0, 0, output.size.width, output.size.height};
            if (!WriteOutput(*buffers[i], *output.image, all, {})) continue;
        }
        done.insert(buffers[i]);
    }
    return done;
}

void CameraDeviceSession::EnsureBokehLens() {
    if (bokeh_lens_ != nullptr || bokeh_open_failed_ || !description_->bokeh().has_value()) return;
    const auto& depth_desc = description_->bokeh()->depth_description;
    if (depth_desc == nullptr) {
        bokeh_open_failed_ = true;
        return;
    }
    auto opened = SessionLens::Open(depth_desc, open_, pipelines_, /*yields=*/false);
    if (!opened.ok()) {
        LOG(WARNING) << name_ << ": cannot open bokeh depth camera: " << opened.error().message();
        bokeh_open_failed_ = true;
        return;
    }
    const std::vector<Size> target = {{1280, 960}};
    auto mode = depth_desc->planner().PlanPreview(target);
    if (!mode.has_value()) mode = depth_desc->planner().Plan(target);
    if (!mode.has_value()) {
        const Size largest = depth_desc->active_array();
        mode = depth_desc->planner().Plan({largest});
    }
    if (!mode.has_value()) {
        LOG(WARNING) << name_ << ": no capture mode for bokeh depth camera";
        bokeh_open_failed_ = true;
        return;
    }
    SessionLens::Plan plan;
    plan.preview = MakePlan(*mode, target);
    (*opened)->Configure(plan);
    bokeh_lens_ = std::move(*opened);
    bokeh_lens_warm_ = false;
    LOG(INFO) << name_ << ": bokeh depth camera opened (" << mode->size.width << "x"
              << mode->size.height << " at " << plan.preview.scale.numerator << "/"
              << plan.preview.scale.denominator << ")";
}

bool CameraDeviceSession::ApplyBokehToImage(const I420Image& main_image, const Rect& region,
                                            Size target_size, const RequestSettings& parsed,
                                            I420Image* out) {
    if (!bokeh_aux_ready_ || !description_->bokeh().has_value()) return false;
    const auto& bokeh = *description_->bokeh();
    if (target_size.width > bokeh.max_size.width || target_size.height > bokeh.max_size.height) {
        return false;
    }
    const Rect parsed_crop = CenterCropToAspect(parsed.region, target_size);
    const Rect full_af = parsed.af_region;
    const int32_t af_cx = full_af.x + full_af.width / 2;
    const int32_t af_cy = full_af.y + full_af.height / 2;
    const int32_t focus_x =
            parsed_crop.width > 0
                    ? static_cast<int32_t>(static_cast<int64_t>(af_cx - parsed_crop.x) *
                                           target_size.width / parsed_crop.width)
                    : target_size.width / 2;
    const int32_t focus_y =
            parsed_crop.height > 0
                    ? static_cast<int32_t>(static_cast<int64_t>(af_cy - parsed_crop.y) *
                                           target_size.height / parsed_crop.height)
                    : target_size.height / 2;
    return RunBokeh(bokeh, main_image, region, target_size, bokeh_aux_frame_,
                    camera().active_array(), bokeh.depth_description->active_array(), focus_x,
                    focus_y, BokehBlurLevel(), out);
}

bool CameraDeviceSession::WriteOutput(OutputBuffer& output, const I420Image& image,
                                      const Rect& region, const Metadata& settings,
                                      bool bokeh_still, const RequestSettings* parsed) {
    if (!WaitForBuffer(output)) return false;

    const Size size = output.stream.size;
    bool ok = false;
    switch (output.stream.format) {
        case PixelFormat::YCBCR_420_888:
            if (auto destination = buffers_->LockYuv(output.handle, size)) {
                ok = ScaleToYuv(image, CenterCropToAspect(region, size), size, *destination,
                                &scratch_);
                buffers_->Unlock(output.handle);
            }
            break;
        case PixelFormat::RGBA_8888:
            if (auto destination = buffers_->Lock(output.handle, size)) {
                ok = ScaleToRgba(image, CenterCropToAspect(region, size), size, *destination,
                                 &scratch_);
                buffers_->Unlock(output.handle);
            }
            break;
        case PixelFormat::BLOB: {
            // BLOB buffers are one row of buffer_size bytes.
            const Size bytes = {output.stream.buffer_size, 1};
            if (auto destination = buffers_->Lock(output.handle, bytes)) {
                const I420Image* source = &image;
                Rect jpeg_region = region;
                if (bokeh_still && parsed != nullptr &&
                    ApplyBokehToImage(image, region, size, *parsed, &bokeh_out_frame_)) {
                    source = &bokeh_out_frame_;
                    jpeg_region = {0, 0, bokeh_out_frame_.width(), bokeh_out_frame_.height()};
                } else if (bokeh_still) {
                    LOG(WARNING) << name_ << ": bokeh failed, encoding unblurred still";
                }
                ok = WriteJpeg(*source, jpeg_region, size, settings, jpeg_context_,
                               destination->data, static_cast<size_t>(output.stream.buffer_size),
                               &jpeg_workspace_);
                buffers_->Unlock(output.handle);
            }
            break;
        }
        case PixelFormat::RAW16:
            if (raw_frame_.size != size) break;
            if (auto destination = buffers_->Lock(output.handle, size)) {
                for (int32_t y = 0; y < size.height; ++y) {
                    memcpy(destination->data + static_cast<ptrdiff_t>(y) * destination->stride_bytes,
                           raw_frame_.samples.data() + static_cast<size_t>(y) * size.width,
                           static_cast<size_t>(size.width) * sizeof(uint16_t));
                }
                buffers_->Unlock(output.handle);
                ok = true;
            }
            break;
        default:
            LOG(ERROR) << name_ << ": stream " << output.stream_id << ": unsupported format "
                       << toString(output.stream.format);
            break;
    }
    return ok;
}

StreamBuffer CameraDeviceSession::ReturnBuffer(OutputBuffer& output, bool ok) {
    StreamBuffer buffer;
    buffer.streamId = output.stream_id;
    buffer.bufferId = output.buffer_id;
    buffer.status = ok ? BufferStatus::OK : BufferStatus::ERROR;
    // A buffer that was never waited for still belongs to its previous
    // user: hand the acquire fence back as release fence. The GPU may still draw
    // to one of a stabilised video.
    if (output.acquire_fence.get() >= 0) {
        buffer.releaseFence.fds.emplace_back(output.acquire_fence.release());
    }
    return buffer;
}

void CameraDeviceSession::Fail(PendingRequest& request, ErrorCode code) {
    NotifyMsg message;
    message.set<NotifyMsg::Tag::error>(
            ErrorMsg{.frameNumber = request.frame_number, .errorStreamId = -1, .errorCode = code});
    Notify({message});

    CaptureResult result;
    result.frameNumber = request.frame_number;
    result.inputBuffer.streamId = -1;
    result.partialResult = 0;
    for (auto& output : request.outputs) {
        result.outputBuffers.push_back(ReturnBuffer(output, false));
    }
    SendResult(std::move(result), nullptr);
}

void CameraDeviceSession::SendResult(CaptureResult result, const Metadata* metadata) {
    std::lock_guard<std::mutex> lock(result_lock_);
    if (metadata != nullptr) {
        device::CameraMetadata aidl = metadata->ToAidl();
        const size_t size = aidl.metadata.size();
        if (result_queue_ != nullptr && size <= result_queue_->availableToWrite() &&
            result_queue_->write(reinterpret_cast<const int8_t*>(aidl.metadata.data()), size)) {
            result.fmqResultSize = static_cast<int64_t>(size);
        } else {
            result.fmqResultSize = 0;
            result.result = std::move(aidl);
        }
    }
    std::vector<CaptureResult> results;
    results.push_back(std::move(result));
    const auto status = callback_->processCaptureResult(results);
    if (!status.isOk()) {
        LOG(ERROR) << name_ << ": processCaptureResult: " << status.getDescription();
    }
}

void CameraDeviceSession::Notify(const std::vector<NotifyMsg>& messages) {
    const auto status = callback_->notify(messages);
    if (!status.isOk()) LOG(ERROR) << name_ << ": notify: " << status.getDescription();
}

}  // namespace aidl::android::hardware::camera::mainline
