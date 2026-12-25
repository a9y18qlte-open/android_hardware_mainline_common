/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "MainlineCamera_Session"

#include "session/CameraDeviceSession.h"

#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstring>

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

// CLOCK_MONOTONIC.
int64_t NowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
            .count();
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

IspTuning LoadTuning(const Properties::DeviceProperties& properties) {
    IspTuning tuning;
    if (properties.tuning.has_value()) {
        if (auto loaded = LoadIspTuning(*properties.tuning)) {
            tuning = std::move(*loaded);
        } else {
            LOG(ERROR) << "cannot load ISP tuning " << *properties.tuning;
        }
    }
    if (properties.black_level.has_value()) tuning.black_level = properties.black_level;
    return tuning;
}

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

CapturePlan MakePlan(const CaptureMode& mode, const std::vector<Size>& outputs) {
    if (!IsIspPixelFormat(mode.fourcc)) return {mode};
    for (const SoftIsp::Scale scale : {SoftIsp::kHalf, SoftIsp::Scale{2, 3}}) {
        if (Fits(mode.size, scale, outputs)) return {mode, scale};
    }
    return {mode};
}

bool SamePlan(const CapturePlan& a, const CapturePlan& b) {
    return a.mode.fourcc == b.mode.fourcc && a.mode.size == b.mode.size && a.scale == b.scale;
}

}  // namespace

std::shared_ptr<CameraDeviceSession> CameraDeviceSession::Create(
        std::string name, std::shared_ptr<const CameraDescription> description,
        std::shared_ptr<device::ICameraDeviceCallback> callback, const DeviceOpeners& open,
        std::shared_ptr<GraphicBuffers> buffers, Status* status, std::shared_ptr<Flash> flash,
        std::shared_ptr<PipelineAllocator> pipelines) {
    auto failed = [&](const ::android::base::ResultError<>& error) {
        LOG(ERROR) << name << ": " << error.message();
        const int code = error.code().value();
        *status = code == ENODEV || code == ENOENT ? Status::CAMERA_DISCONNECTED
                  : code == EBUSY                  ? Status::CAMERA_IN_USE
                                                   : Status::INTERNAL_ERROR;
        return nullptr;
    };

    std::string node = description->candidate().info.path;
    std::shared_ptr<const MediaPipeline> path = description->candidate().pipeline;
    std::unique_ptr<PipelineAllocator::Lease> lease;
    if (path != nullptr && pipelines != nullptr) {
        lease = pipelines->Acquire(path);
        if (lease == nullptr) {
            LOG(ERROR) << name << ": the open cameras use its hardware";
            *status = Status::MAX_CAMERAS_IN_USE;
            return nullptr;
        }
        path = lease->pipeline();
        node = path->video_node;
    }

    auto device = open.video(node);
    if (!device.ok()) return failed(device.error());
    std::unique_ptr<PipelineController> pipeline;
    if (path != nullptr) {
        auto controller = PipelineController::Open(path, open);
        if (!controller.ok()) return failed(controller.error());
        pipeline = std::move(*controller);
    }

    auto session = ::ndk::SharedRefBase::make<CameraDeviceSession>(
            std::move(name), std::move(description), std::move(callback), std::move(*device),
            std::move(pipeline), std::move(buffers), std::move(flash));
    session->lease_ = std::move(lease);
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
                                         std::unique_ptr<VideoDevice> device,
                                         std::unique_ptr<PipelineController> pipeline,
                                         std::shared_ptr<GraphicBuffers> buffers,
                                         std::shared_ptr<Flash> flash)
    : name_(std::move(name)),
      description_(std::move(description)),
      callback_(std::move(callback)),
      buffers_(std::move(buffers)),
      flash_(std::move(flash)),
      capture_(std::move(device), std::move(pipeline),
               LoadTuning(description_->candidate().properties), description_->active_array()),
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
    capture_.Stop();
    capture_.ParkLens();
    if (flash_ != nullptr) flash_->Release();
    FreeAllBuffersLocked();
    streams_.clear();
    lease_.reset();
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

    // Still captures may need a larger capture mode than the other outputs;
    // those run in the mode that suits them, and still captures switch over.
    std::vector<Size> sizes;
    std::vector<Size> preview_sizes;
    for (const auto& stream : config.streams) {
        // Raw frames are not scaled.
        if (stream.format == PixelFormat::RAW16) continue;
        sizes.push_back({stream.width, stream.height});
        if (stream.format != PixelFormat::BLOB) preview_sizes.push_back(sizes.back());
    }
    const CapturePlan still = MakePlan(*mode, sizes);
    CapturePlan preview = still;
    if (!preview_sizes.empty() && preview_sizes.size() < config.streams.size()) {
        const auto preview_mode = description_->planner().Plan(preview_sizes);
        preview = MakePlan(preview_mode.value_or(*mode), preview_sizes);
    }

    const bool prefer_rgb = description_->candidate().prefer_rgb;
    std::map<int32_t, OutputStream> streams;
    for (const auto& stream : config.streams) {
        const PixelFormat format = EffectiveFormat(stream, prefer_rgb);
        // The framework sizes JPEG buffers itself and says so in bufferSize.
        const int32_t buffer_size = format != PixelFormat::BLOB ? 0
                                    : stream.bufferSize > 0     ? stream.bufferSize
                                                                : description_->jpeg_max_size();
        streams[stream.id] = {{stream.width, stream.height}, format, buffer_size};

        device::HalStream hal;
        hal.id = stream.id;
        hal.overrideFormat = format;
        hal.producerUsage = BufferUsage::CPU_WRITE_OFTEN;
        hal.consumerUsage = static_cast<BufferUsage>(0);
        hal.maxBuffers = kPipelineMaxDepth;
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
    if (SamePlan(preview, still)) {
        capture_.Configure(preview);
    } else {
        capture_.Configure(preview, still);
    }
    LOG(INFO) << name_ << ": capture " << preview.mode.size.width << "x"
              << preview.mode.size.height << " at " << preview.scale.numerator << "/"
              << preview.scale.denominator << ", still " << still.mode.size.width << "x"
              << still.mode.size.height << " at " << still.scale.numerator << "/"
              << still.scale.denominator;
    return ::ndk::ScopedAStatus::ok();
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
        const device::CameraMetadata& /*old_params*/, const device::CameraMetadata& /*new_params*/,
        bool* required) {
    // There are no session parameters.
    *required = false;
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
            changed_.wait(lock, [&] { return stopping_ || !queue_.empty(); });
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
}

void CameraDeviceSession::Process(PendingRequest& request, uint8_t pipeline_depth) {
    if (device_lost_) {
        Fail(request, ErrorCode::ERROR_REQUEST);
        return;
    }

    const RequestSettings parsed = ParseSettings(*request.settings, *description_);
    const FlashControl::Plan flash = flash_control_.Begin(
            parsed, NowNs(),
            !description_->has_isp() || capture_.exposure().ae_settled);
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
    const ::android::base::Result<int64_t> captured =
            CaptureImage(parsed, strobe, still, raw, raw_only, flash.not_before_ns);
    if (flash.lit && !flash.keep_lit) {
        // Fired for this frame only.
        LightFlash(false);
        flash_control_.Unlit();
    }
    if (!captured.ok()) {
        LOG(ERROR) << name_ << ": request " << request.frame_number << ": "
                   << captured.error().message();
        if (captured.error().code().value() == ENODEV) {
            // The device is gone for good.
            device_lost_ = true;
            NotifyMsg message;
            message.set<NotifyMsg::Tag::error>(ErrorMsg{
                    .frameNumber = 0, .errorStreamId = -1, .errorCode = ErrorCode::ERROR_DEVICE});
            Notify({message});
        }
        Fail(request, ErrorCode::ERROR_REQUEST);
        return;
    }
    const int64_t timestamp = *captured;
    const ExposureState& exposed = capture_.exposure();
    if (!strobe && HasCurrentLight()) (flash_lit_ ? lit_ : unlit_) = capture_.measurement();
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
        if (raw) {
            std::fill(raw_frame_.samples.begin(), raw_frame_.samples.end(),
                      static_cast<uint16_t>(description_->raw_output()->black_level));
        }
    }

    Metadata metadata = BuildResult(*request.settings, parsed, timestamp, pipeline_depth);
    metadata.SetU8(ANDROID_CONTROL_AE_STATE, flash.ae_state);
    metadata.SetU8(ANDROID_FLASH_STATE, flash.flash_state);
    if (description_->has_isp()) {
        const ExposureState& exp = capture_.exposure();
        if (parsed.awb_mode == ANDROID_CONTROL_AWB_MODE_AUTO && !parsed.awb_lock &&
            !exp.awb_settled) {
            metadata.SetU8(ANDROID_CONTROL_AWB_STATE, ANDROID_CONTROL_AWB_STATE_SEARCHING);
        }
        metadata.SetU8(ANDROID_CONTROL_LOW_LIGHT_BOOST_STATE,
                       exp.low_light_boost_active
                               ? ANDROID_CONTROL_LOW_LIGHT_BOOST_STATE_ACTIVE
                               : ANDROID_CONTROL_LOW_LIGHT_BOOST_STATE_INACTIVE);
        metadata.SetI32(ANDROID_CONTROL_POST_RAW_SENSITIVITY_BOOST,
                        exp.valid ? exp.post_raw_sensitivity_boost : 100);
        if (const auto range = description_->exposure_time_range()) {
            const int64_t exposure_ns =
                    exp.exposure_time_ns.has_value()
                            ? std::clamp(*exp.exposure_time_ns, (*range)[0], (*range)[1])
                            : (*range)[0];
            metadata.SetI64(ANDROID_SENSOR_EXPOSURE_TIME, exposure_ns);
        }
        if (const auto range = description_->sensitivity_range()) {
            const int32_t iso = exp.sensitivity.has_value()
                                        ? std::clamp(*exp.sensitivity, (*range)[0], (*range)[1])
                                        : CameraDescription::kBaseIso;
            metadata.SetI32(ANDROID_SENSOR_SENSITIVITY, iso);
        }
        if (description_->has_manual_exposure()) {
            if (exp.frame_duration_ns.has_value()) {
                metadata.SetI64(ANDROID_SENSOR_FRAME_DURATION, *exp.frame_duration_ns);
            }
        }
    }
    if (description_->post_processing().has_value() && capture_.exposure().valid) {
        AddPostProcessingMetadata(capture_.exposure(), parsed, &metadata);
    }
    if (description_->raw_output().has_value()) AddRawMetadata(capture_.exposure(), &metadata);
    if (description_->has_lens()) {
        const FocusState& af = capture_.focus();
        metadata.SetU8(ANDROID_CONTROL_AF_STATE, af.state);
        metadata.SetU8(ANDROID_LENS_STATE,
                       af.moving ? ANDROID_LENS_STATE_MOVING : ANDROID_LENS_STATE_STATIONARY);
        metadata.SetFloat(ANDROID_LENS_FOCUS_DISTANCE, af.distance);
    }

    const Rect region = raw_only ? Rect{} : capture_.MapRegion(parsed.region);
    CaptureResult result;
    result.frameNumber = request.frame_number;
    result.inputBuffer.streamId = -1;
    result.partialResult = 1;
    std::vector<NotifyMsg> errors;
    for (auto& output : request.outputs) {
        const bool ok = WriteOutput(output, frame_, region, metadata);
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

void CameraDeviceSession::AddPostProcessingMetadata(const ExposureState& exposure,
                                                    const RequestSettings& settings,
                                                    Metadata* metadata) const {
    const auto& defaults = *description_->post_processing();
    const IspLook& look = exposure.look;
    metadata->Set(ANDROID_COLOR_CORRECTION_GAINS,
                  std::vector<float>{static_cast<float>(exposure.red_gain), 1.0f, 1.0f,
                                     static_cast<float>(exposure.blue_gain)});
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
    const auto& measurement = capture_.measurement();
    return measurement.has_value() && measurement->exposed_ns > flash_changed_ns_;
}

std::optional<Measurement> CameraDeviceSession::MeterLight(const RequestSettings& settings,
                                                           int64_t until_ns) {
    RequestSettings metering = settings;
    metering.high_quality_still = false;
    const int64_t start_ns = NowNs();
    std::optional<Measurement> measurement;
    while (NowNs() - start_ns < kMaxMeterNs) {
        if (auto prepared = capture_.Prepare(metering); !prepared.ok()) break;
        if (!capture_.Capture(&frame_).ok()) break;
        if (!HasCurrentLight()) continue;
        measurement = capture_.measurement();
        if (capture_.exposure().ae_settled && NowNs() >= until_ns) break;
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
        if (auto prepared = capture_.Prepare(settings, still, raw); !prepared.ok()) {
            return prepared.error();
        }
        return capture_.Capture(image, {.not_before_ns = not_before_ns}, raw_image);
    }

    if (settings.ae_mode == ANDROID_CONTROL_AE_MODE_OFF) {
        capture_.BeginFlash(std::nullopt, std::nullopt);
    } else {
        // The pre-flash may have done this already.
        if (!lit_.has_value() || !capture_.exposure().ae_settled || NowNs() < not_before_ns) {
            lit_ = MeterLight(settings, not_before_ns);
        }
        capture_.BeginFlash(unlit_, lit_);
    }
    ::android::base::Result<int64_t> captured = [&]() -> ::android::base::Result<int64_t> {
        if (auto prepared = capture_.Prepare(settings, still, raw); !prepared.ok()) {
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
        return capture_.Capture(image, light, raw_image);
    }();
    LightFlash(false);
    capture_.EndFlash();
    return captured;
}

bool CameraDeviceSession::WriteOutput(OutputBuffer& output, const I420Image& image,
                                      const Rect& region, const Metadata& settings) {
    if (output.acquire_fence.get() >= 0) {
        if (sync_wait(output.acquire_fence.get(), kAcquireFenceTimeoutMs) != 0) {
            PLOG(ERROR) << name_ << ": buffer " << output.buffer_id << " of stream "
                        << output.stream_id << " not released in time";
            return false;
        }
        output.acquire_fence.reset();
    }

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
                ok = WriteJpeg(image, region, size, settings, jpeg_context_, destination->data,
                               static_cast<size_t>(output.stream.buffer_size), &jpeg_workspace_);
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
    // user: hand the acquire fence back as release fence.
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
