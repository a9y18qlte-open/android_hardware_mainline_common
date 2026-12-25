/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "MainlineCamera_Capture"

#include "session/CaptureStream.h"

#include <linux/videodev2.h>
#include <time.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <future>
#include <memory>
#include <utility>
#include <vector>

#include <android-base/logging.h>

#include "convert/FormatConverter.h"
#include "device/CameraDescription.h"
#include "isp/ToneMap.h"
#include "v4l2/PixelFormats.h"

namespace aidl::android::hardware::camera::mainline {

namespace {

using ::android::base::Error;
using ::android::base::Result;

// Frames to skip at most (corrupt or undecodable) before giving up on a
// request.
constexpr int kMaxSkippedFrames = 4;
// Frames older than requested to skip at most (frames queued before the flash
// came on, plus its settling time).
constexpr int kMaxStaleFrames = 30;

// Shortest time to wait for a frame; some devices take a while to deliver the
// first one after streaming starts.
constexpr std::chrono::milliseconds kMinFrameTimeout{1500};
// Lines of a frame sensors cannot expose for, unless their controls say more
// (22 for the IMX576, 64 in its fast modes).
constexpr int32_t kExposureMarginLines = 32;

constexpr uint32_t kCaptureBuffers = 6;
// Of the large frames of a still, which take long to allocate.
constexpr uint32_t kStillBuffers = 4;
// From this frame rate on, a delay may not cost a frame.
constexpr double kFastFrameRate = 45.0;
// How long frames may wait then, as a rate.
constexpr double kBacklogRate = 15.0;
// About that many of those frames are measured per second.
constexpr double kMeasureRate = 30.0;

// Frames a still capture is the average of, and how much longer that may take.
constexpr int kBurstFrames = 4;
constexpr int64_t kMaxBurstNs = 350'000'000;
// It pays from this gain on, or when shadows are lifted by this much.
constexpr double kBurstGain = 3.0;
constexpr double kBurstLift = 2.0;

// Images the hardware ISP may miss in a row before the software ISP takes over.
constexpr int kMaxHardwareFailures = 3;
// Margin before active readout starts for sensor register latching and VFE EOF
// interrupt delay (measured on imx576: 16.48 ms missed, 18.42 ms latched for
// a 16.26 ms active readout).
constexpr int64_t kSensorLatchMarginNs = 2'000'000;

int64_t Now(clockid_t clock) {
    timespec ts;
    clock_gettime(clock, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1'000'000'000LL + ts.tv_nsec;
}

bool SameInterval(const Fraction& a, const Fraction& b) {
    return static_cast<uint64_t>(a.numerator) * b.denominator ==
           static_cast<uint64_t>(b.numerator) * a.denominator;
}

Isp3A::AwbMode ToAwbMode(uint8_t mode) {
    switch (mode) {
        case ANDROID_CONTROL_AWB_MODE_OFF:
            return Isp3A::AwbMode::kOff;
        case ANDROID_CONTROL_AWB_MODE_INCANDESCENT:
            return Isp3A::AwbMode::kIncandescent;
        case ANDROID_CONTROL_AWB_MODE_FLUORESCENT:
            return Isp3A::AwbMode::kFluorescent;
        case ANDROID_CONTROL_AWB_MODE_WARM_FLUORESCENT:
            return Isp3A::AwbMode::kWarmFluorescent;
        case ANDROID_CONTROL_AWB_MODE_DAYLIGHT:
            return Isp3A::AwbMode::kDaylight;
        case ANDROID_CONTROL_AWB_MODE_CLOUDY_DAYLIGHT:
            return Isp3A::AwbMode::kCloudyDaylight;
        case ANDROID_CONTROL_AWB_MODE_SHADE:
            return Isp3A::AwbMode::kShade;
        default:
            return Isp3A::AwbMode::kAuto;
    }
}

Autofocus::SceneHint BuildSceneHint(const IspStats& stats, bool ae_settled) {
    Autofocus::SceneHint hint;
    hint.ae_settled = ae_settled;
    constexpr size_t kExpected = IspStats::kZoneColumns * IspStats::kZoneRows;
    if (!stats.valid || stats.zones.size() != kExpected) return hint;
    double mean = 0.0;
    for (int ry = 0; ry < 3; ++ry) {
        for (int rx = 0; rx < 4; ++rx) {
            double sum = 0.0;
            for (int dy = 0; dy < 4; ++dy) {
                for (int dx = 0; dx < 4; ++dx) {
                    const int row = ry * 4 + dy;
                    const int col = rx * 4 + dx;
                    sum += stats.zones[row * IspStats::kZoneColumns + col].green;
                }
            }
            const double avg = sum / 16.0;
            hint.zones[ry * 4 + rx] = avg;
            mean += avg;
        }
    }
    mean /= Autofocus::SceneHint::kZones;
    if (mean <= 1e-6) return hint;
    for (double& zone : hint.zones) zone /= mean;
    hint.has_zones = true;
    return hint;
}

}  // namespace

CaptureStream::CaptureStream(std::unique_ptr<VideoDevice> device,
                             std::unique_ptr<PipelineController> pipeline,
                             IspTuning tuning, Size active_array)
    : device_(std::move(device)),
      pipeline_(std::move(pipeline)),
      sensor_(pipeline_ != nullptr ? pipeline_->sensor()
                                   : static_cast<ControlDevice*>(device_.get())),
      controls_(sensor_),
      isp_(std::move(tuning)),
      isp_3a_(sensor_, isp_.tuning().gain_model, isp_.tuning().white_locus,
              isp_.tuning().noise),
      af_(pipeline_ != nullptr ? pipeline_->lens() : nullptr, isp_.tuning().focus_range,
          isp_.tuning().focus_settle_ns),
      active_array_(active_array) {}

CaptureStream::~CaptureStream() {
    Stop();
}

void CaptureStream::Settle() {
    if (pending_.valid()) prefetched_ = pending_.get();
}

void CaptureStream::Discard() {
    Settle();
    prefetched_.reset();
}

double CaptureStream::FrameRate() const {
    const int64_t interval_ns = interval_.ToNanoseconds();
    return interval_ns > 0 ? 1e9 / interval_ns : 0.0;
}

bool CaptureStream::IsFast() const {
    return FrameRate() > kFastFrameRate;
}

size_t CaptureStream::Backlog() const {
    return IsFast() ? static_cast<size_t>(std::lround(FrameRate() / kBacklogRate)) : 0;
}

void CaptureStream::Configure(const CapturePlan& preview, std::optional<CapturePlan> still,
                              std::optional<CapturePlan> fast) {
    Stop();
    preview_ = preview;
    normal_ = preview;
    fast_ = std::move(fast);
    still_ = std::move(still);
    mode_ = preview.mode;
    frame_size_ = mode_.size;
    format_.reset();
    interval_ = {};
    raw_ = IsIspPixelFormat(mode_.fourcc);
    carried_exposure_.reset();
    roi_.reset();
    frame_roi_.reset();
    image_size_ = {};
}

Size CaptureStream::ProcessedSize() const {
    if (!raw_) return frame_size_;
    const SoftIsp::Scale scale = isp_.scale();
    return {static_cast<int32_t>(SoftIsp::Scaled(frame_size_.width, scale)),
            static_cast<int32_t>(SoftIsp::Scaled(frame_size_.height, scale))};
}

Rect CaptureStream::MapRegionFor(const Rect& region, const std::optional<Rect>& roi,
                                 Size image) const {
    if (!roi.has_value()) return ToCaptureCoordinates(region, active_array_, image, mode_.field);
    const Rect raw = ToCaptureCoordinates(region, active_array_, frame_size_, mode_.field);
    Rect mapped;
    mapped.x = std::clamp(raw.x - roi->x, 0, std::max(0, roi->width - 2));
    mapped.y = std::clamp(raw.y - roi->y, 0, std::max(0, roi->height - 2));
    mapped.width = std::clamp(raw.width, 2, roi->width - mapped.x);
    mapped.height = std::clamp(raw.height, 2, roi->height - mapped.y);
    return mapped;
}

Rect CaptureStream::MapRegion(const Rect& active_array_region) const {
    return MapRegionFor(active_array_region, frame_roi_, image_size_);
}

FrameGeometry CaptureStream::Geometry() const {
    const Rect shown = frame_roi_.value_or(Rect{0, 0, frame_size_.width, frame_size_.height});
    if (shown.width <= 0 || shown.height <= 0) return {};
    const double scale_x = static_cast<double>(image_size_.width) / shown.width;
    const double scale_y = static_cast<double>(image_size_.height) / shown.height;
    const FieldOfView& field = mode_.field;
    const double array_width = frame_size_.width / field.width;
    const double array_height = frame_size_.height / field.height;
    return {.array_width = array_width * scale_x,
            .center_x = ((0.5 - field.x) * array_width - shown.x) * scale_x,
            .center_y = ((0.5 - field.y) * array_height - shown.y) * scale_y,
            .readout_ns = shown.height * LineNs(),
            .after_ns = (frame_size_.height - shown.y - shown.height) * LineNs()};
}

void CaptureStream::ConfigureHardwareIsp() {
    if (!raw_ || pipeline_ == nullptr || !pipeline_->has_isp() ||
        mode_.fourcc != preview_.mode.fourcc || mode_.size != preview_.mode.size ||
        frame_size_.width > HardwareIsp::kMaxWidth) {
        return;
    }
    Size wanted = preview_.image;
    if (wanted.Area() == 0) {
        wanted = {static_cast<int32_t>(SoftIsp::Scaled(frame_size_.width, preview_.scale)),
                  static_cast<int32_t>(SoftIsp::Scaled(frame_size_.height, preview_.scale))};
    }
    const Size output = HardwareIsp::OutputSize({std::min(wanted.width, frame_size_.width),
                                                 std::min(wanted.height, frame_size_.height)});
    auto size = pipeline_->ConfigureIsp(output);
    if (!size.ok()) {
        LOG(WARNING) << "not using the hardware ISP: " << size.error().message();
        return;
    }
    hardware_isp_.emplace(pipeline_->isp_controls(), isp_.tuning());
    low_bits_ = {};
    LOG(INFO) << pipeline_->isp_device()->Info().name << ": hardware ISP makes " << size->width
              << "x" << size->height << " images";
}

void CaptureStream::DropHardwareIsp() {
    if (!hardware_isp_.has_value()) return;
    pending_isp_frame_.reset();
    pipeline_->isp_device()->StopStreaming();
    pipeline_->DisableIsp();
    hardware_isp_.reset();
}

Result<void> CaptureStream::StartStreaming() {
    // Some sensors do not answer now and then right after power on.
    const uint32_t buffers =
            still_quality_ && !hardware_isp_.has_value()
                    ? kStillBuffers
                    : kCaptureBuffers + static_cast<uint32_t>(Backlog());
    const auto prepare = [&](VideoDevice* device, size_t backlog) {
        device->SetBacklog(backlog);
        return device->PrepareBuffers(buffers);
    };
    const auto stream_on = [&](VideoDevice* device) {
        auto started = device->StreamOn();
        if (!started.ok() && started.error().code().value() == ETIMEDOUT) {
            LOG(WARNING) << started.error().message() << ", trying again";
            if (auto prepared = device->PrepareBuffers(buffers); !prepared.ok()) {
                return prepared;
            }
            started = device->StreamOn();
        }
        return started;
    };
    hardware_failures_ = 0;
    if (hardware_isp_.has_value()) {
        if (!hardware_isp_->Start(isp_3a_.params())) {
            LOG(WARNING) << "not using the hardware ISP: it does not take its settings";
            DropHardwareIsp();
        } else if (auto prepared = prepare(pipeline_->isp_device(), buffers); !prepared.ok()) {
            LOG(WARNING) << "not using the hardware ISP: " << prepared.error().message();
            DropHardwareIsp();
        }
    }
    if (auto prepared = prepare(device_.get(), Backlog()); !prepared.ok()) {
        if (hardware_isp_.has_value()) DropHardwareIsp();
        return prepared;
    }
    // Prepare both buffer rings while the sensor is still idle, then issue
    // STREAMON on the hardware ISP right before the raw stream so both nodes
    // arm within <1 ms and the ISP can never start a frame ahead of raw due to
    // buffer allocation delay (and any rare race leaves the ISP older, not
    // ahead). Keep all ready ISP frames so ReadHardwareImage() matches
    // timestamps instead of dropping a matching frame when a newer one arrives.
    if (hardware_isp_.has_value()) {
        if (auto isp_started = stream_on(pipeline_->isp_device()); !isp_started.ok()) {
            LOG(WARNING) << "not using the hardware ISP: " << isp_started.error().message();
            DropHardwareIsp();
        }
    }
    auto started = stream_on(device_.get());
    if (!started.ok() && hardware_isp_.has_value() && started.error().code().value() != ENODEV) {
        LOG(WARNING) << "not using the hardware ISP: " << started.error().message();
        DropHardwareIsp();
        started = device_->StartStreaming(buffers);
    }
    return started;
}

void CaptureStream::StopStreaming() {
    if (raw_) isp_3a_.ResetFrameLength();
    settled_after_ns_ = 0;
    settle_frames_ = 0;
    pending_isp_frame_.reset();
    device_->StopStreaming();
    if (hardware_isp_.has_value()) pipeline_->isp_device()->StopStreaming();
}

CaptureStream::HardwareImage CaptureStream::ReadHardwareImage(int64_t frame_ns, I420Image* image) {
    VideoDevice* device = pipeline_->isp_device();
    const int64_t interval_ns = FrameNs();
    const auto timeout = std::max(std::chrono::milliseconds(100),
                                  std::chrono::milliseconds(2 * interval_ns / 1'000'000));
    const size_t attempts = kCaptureBuffers + Backlog() + frame_step_ + 1;
    for (size_t attempt = 0; attempt < attempts; ++attempt) {
        std::optional<CapturedFrame> frame = std::exchange(pending_isp_frame_, std::nullopt);
        if (!frame.has_value()) {
            auto dequeued = device->DequeueFrame(timeout);
            if (!dequeued.ok()) {
                LOG(WARNING) << dequeued.error().message();
                return HardwareImage::kFailed;
            }
            frame = std::move(*dequeued);
        }
        const bool older = frame_ns > 0 && frame->timestamp_ns > 0 &&
                           frame->timestamp_ns < frame_ns - interval_ns / 2;
        const bool newer = frame_ns > 0 && frame->timestamp_ns > 0 &&
                           frame->timestamp_ns > frame_ns + interval_ns / 2;
        if (newer) {
            LOG(WARNING) << device->Info().name << ": hardware ISP frame is "
                         << (frame->timestamp_ns - frame_ns) / 1'000'000
                         << " ms ahead of the raw frame";
            pending_isp_frame_ = std::move(frame);
            return HardwareImage::kAhead;
        }
        const bool converted =
                !older && ConvertToI420(pipeline_->isp_format(), *frame, image);
        if (auto queued = device->QueueFrame(frame->index); !queued.ok()) {
            LOG(WARNING) << queued.error().message();
        }
        if (!older) return converted ? HardwareImage::kOk : HardwareImage::kFailed;
    }
    return HardwareImage::kFailed;
}

void CaptureStream::SkipHardwareImages() {
    if (!hardware_isp_.has_value()) return;
    VideoDevice* device = pipeline_->isp_device();
    if (pending_isp_frame_.has_value()) {
        if (auto queued = device->QueueFrame(pending_isp_frame_->index); !queued.ok()) {
            LOG(WARNING) << queued.error().message();
        }
        pending_isp_frame_.reset();
    }
    const size_t limit = kCaptureBuffers + Backlog();
    for (size_t i = 0; i < limit; ++i) {
        auto frame = device->DequeueFrame(std::chrono::milliseconds(0));
        if (!frame.ok()) break;
        if (auto queued = device->QueueFrame(frame->index); !queued.ok()) {
            LOG(WARNING) << queued.error().message();
        }
    }
}

Result<void> CaptureStream::Prepare(const RequestSettings& settings, bool still, bool raw) {
    Settle();
    if (still) prefetched_.reset();
    prefetch_ = !still;
    const uint32_t frame_step = static_cast<uint32_t>(std::max(settings.frame_step, 1));
    if (frame_step != frame_step_) prefetched_.reset();
    frame_step_ = frame_step;
    const SoftIsp::Scale scale = isp_.scale();
    if (!still) {
        const auto reaches = [&](const CapturePlan& plan) {
            const int64_t duration = plan.mode.MinFrameDurationNs();
            return duration > 0 && 1e9 / duration + 0.5 >= settings.fps_range[1];
        };
        preview_ = fast_.has_value() && !reaches(normal_) ? *fast_ : normal_;
    }
    CapturePlan plan = still && still_.has_value() ? *still_ : preview_;
    if (still && !raw && still_.has_value() && raw_ && device_->IsStreaming() &&
        mode_.size == preview_.mode.size && mode_.fourcc == preview_.mode.fourcc) {
        // Too dark for the still mode: AE already uses digital gain, which
        // the still mode would need more of than there is.
        const IspTuning& tuning = isp_.tuning();
        const double ratio =
                tuning.Sensitivity(preview_.mode.size.width, preview_.mode.size.height) /
                tuning.Sensitivity(still_->mode.size.width, still_->mode.size.height);
        if (isp_3a_.params().digital_gain * ratio > Isp3A::kMaxDigitalGain) {
            plan = {preview_.mode, SoftIsp::kFull};
        }
    }
    if (plan.mode.fourcc != mode_.fourcc || plan.mode.size != mode_.size) {
        if (raw_ && device_->IsStreaming()) {
            carried_exposure_ = isp_3a_.TotalExposure() *
                                isp_.tuning().Sensitivity(mode_.size.width, mode_.size.height);
        }
        Stop();
        DropHardwareIsp();
        mode_ = plan.mode;
        format_.reset();
        interval_ = {};
        raw_ = IsIspPixelFormat(mode_.fourcc);
        if (!raw_) carried_exposure_.reset();
    }
    isp_.SetScale(raw_ ? plan.scale : SoftIsp::kFull);
    if (raw_) isp_.SetField(mode_.field);
    if (isp_.scale() != scale) prefetched_.reset();
    still_quality_ = still && raw_ && settings.still_capture && isp_.scale() == SoftIsp::kFull;
    still_burst_ = still_quality_ && !raw && settings.ae_mode != ANDROID_CONTROL_AE_MODE_OFF;
    force_burst_ = settings.scene_force_burst;
    if (!still) isp_.FinishStills();

    const Fraction target = ChooseFrameInterval(mode_.intervals, settings.fps_range[1]);

    if (!device_->IsStreaming() || !SameInterval(target, interval_)) {
        prefetched_.reset();
        StopStreaming();
        if (!format_.has_value()) {
            DropHardwareIsp();
            frame_size_ = mode_.size;
            if (pipeline_ != nullptr) {
                auto size = pipeline_->Configure(mode_.fourcc, mode_.size);
                if (!size.ok()) return size.error();
                frame_size_ = *size;
            }
            auto format = device_->SetFormat(mode_.fourcc, static_cast<uint32_t>(frame_size_.width),
                                             static_cast<uint32_t>(frame_size_.height));
            if (!format.ok()) return format.error();
            format_ = *format;
            ConfigureHardwareIsp();
            controls_.Reset();
        }
        if (raw_ && pipeline_ != nullptr && sensor_ != nullptr) {
            // A process that died may have left long frames behind.
            const auto range = sensor_->GetControlRange(V4L2_CID_VBLANK);
            const auto blanking = sensor_->GetControl(V4L2_CID_VBLANK);
            if (range.has_value() && blanking.has_value() && *blanking != range->default_value) {
                sensor_->SetControl(V4L2_CID_VBLANK, range->default_value);
            }
        }
        // Behind a media controller the sensor sets the pace.
        auto applied = pipeline_ != nullptr ? pipeline_->SetFrameInterval(target)
                                            : device_->SetFrameInterval(target);
        if (applied.ok()) {
            LOG(DEBUG) << device_->Info().name << ": frame interval " << applied->numerator << "/"
                       << applied->denominator;
        } else {
            LOG(DEBUG) << applied.error().message();
        }
        interval_ = target;
        // Sensor controls set now apply from the first frame.
        frame_lines_ = 0;
        if (raw_ && sensor_ != nullptr) {
            if (auto blanking = sensor_->GetControl(V4L2_CID_VBLANK); blanking.has_value()) {
                frame_lines_ = frame_size_.height + *blanking;
            }
            exposure_margin_ = kExposureMarginLines;
            const auto exposure = sensor_->GetControlRange(V4L2_CID_EXPOSURE);
            if (exposure.has_value() && frame_lines_ > 0 &&
                exposure->maximum > frame_lines_ / 2) {
                exposure_margin_ = std::max(exposure_margin_, frame_lines_ - exposure->maximum);
            }
        }
        if (raw_) {
            isp_3a_.Start();
            Apply3ASettings(settings);
            if (carried_exposure_.has_value() && settings.ae_mode != ANDROID_CONTROL_AE_MODE_OFF) {
                isp_3a_.SetTotalExposure(
                        *carried_exposure_ /
                        isp_.tuning().Sensitivity(mode_.size.width, mode_.size.height));
            }
            carried_exposure_.reset();
            sensor_history_.Start(SensorState());
        }
        if (auto started = StartStreaming(); !started.ok()) {
            return started.error();
        }
        LOG(INFO) << device_->Info().name << ": capturing " << FourccToString(mode_.fourcc) << " "
                  << frame_size_.width << "x" << frame_size_.height << " at "
                  << target.denominator / std::max(target.numerator, 1u) << " fps";
    }

    const bool hardware_images = hardware_isp_.has_value() && !still &&
                                 !settings.high_quality_still &&
                                 HardwareIsp::Supports(settings.look);
    if (hardware_images != hardware_images_) prefetched_.reset();
    hardware_images_ = hardware_images;

    std::optional<Rect> new_roi;
    // Stabilisation and GPU upscaling need the whole hardware ISP frame.
    const bool whole = hardware_images_ && (IsFast() || settings.stabilize || preview_.upscale);
    if (raw_ && !whole && active_array_.width > 0 &&
        active_array_.height > 0 &&
        (settings.region.width < active_array_.width ||
         settings.region.height < active_array_.height)) {
        const Rect raw_region =
                ToCaptureCoordinates(settings.region, active_array_, frame_size_, mode_.field);
        const int32_t max_w = frame_size_.width & ~1;
        const int32_t max_h = frame_size_.height & ~1;
        if (max_w >= 4 && max_h >= 4) {
            const int32_t x0 = std::clamp(raw_region.x & ~1, 0, max_w - 4);
            const int32_t y0 = std::clamp(raw_region.y & ~1, 0, max_h - 4);
            const int32_t x1 =
                    std::clamp((raw_region.x + raw_region.width + 1) & ~1, x0 + 4, max_w);
            const int32_t y1 =
                    std::clamp((raw_region.y + raw_region.height + 1) & ~1, y0 + 4, max_h);
            const Rect candidate = {x0, y0, x1 - x0, y1 - y0};
            const SoftIsp::Scale active_scale = isp_.scale();
            const bool full = active_scale.numerator >= active_scale.denominator;
            const int32_t budget_w =
                    static_cast<int32_t>(SoftIsp::Scaled(frame_size_.width, active_scale)) + 2;
            const int32_t budget_h =
                    static_cast<int32_t>(SoftIsp::Scaled(frame_size_.height, active_scale)) + 2;
            if ((full && (candidate.width < max_w || candidate.height < max_h)) ||
                (!full && candidate.width <= budget_w && candidate.height <= budget_h)) {
                new_roi = candidate;
            }
        }
    }
    if (new_roi != roi_) prefetched_.reset();
    roi_ = new_roi;

    af_.Apply({.mode = settings.af_mode,
               .trigger = settings.af_trigger,
               .distance = settings.focus_distance,
               .region = settings.af_region},
              Now(CLOCK_MONOTONIC));
    af_region_ = settings.af_region;
    af_frames_ = mode_.fourcc == preview_.mode.fourcc && mode_.size == preview_.mode.size;

    controls_.SetConstantFrameRate(settings.fps_range[0] == settings.fps_range[1]);
    controls_.SetAeLock(settings.ae_lock);
    controls_.SetAwbLock(settings.awb_lock);
    const int changes = isp_3a_.manual_changes();
    const int64_t old_frame_ns = FrameNs();
    const double old_digital = isp_3a_.params().digital_gain;
    const IspLook old_look = isp_3a_.params().look;
    const double old_red = isp_3a_.params().red_gain;
    const double old_blue = isp_3a_.params().blue_gain;
    Apply3ASettings(settings);
    const int64_t new_frame_ns = FrameNs();
    if (raw_) sensor_history_.Set(SensorState(), Now(CLOCK_MONOTONIC));
    const bool isp_changed =
            hardware_images_ &&
            (settings.ae_mode == ANDROID_CONTROL_AE_MODE_OFF ||
             settings.awb_mode == ANDROID_CONTROL_AWB_MODE_OFF) &&
            (std::abs(isp_3a_.params().digital_gain - old_digital) > 1e-3 ||
             !(isp_3a_.params().look == old_look) ||
             std::abs(isp_3a_.params().red_gain - old_red) > 1e-3 ||
             std::abs(isp_3a_.params().blue_gain - old_blue) > 1e-3);
    if (hardware_isp_.has_value()) hardware_isp_->Apply(isp_3a_.params());
    const bool manual_changed = isp_3a_.manual_changes() != changes ||
                                (settings.ae_mode == ANDROID_CONTROL_AE_MODE_OFF &&
                                 old_frame_ns != new_frame_ns);
    if (manual_changed) {
        prefetched_.reset();
        WaitForExposure(old_frame_ns);
    } else if (isp_changed) {
        prefetched_.reset();
        settle_frames_ = std::max(settle_frames_, 1);
    }
    return {};
}

void CaptureStream::WaitForExposure(int64_t old_frame_ns) {
    // The sensor finishes the current frame and the one it already exposes.
    settled_after_ns_ = Now(CLOCK_MONOTONIC) + old_frame_ns + FrameNs();
}

double CaptureStream::Sensitivity() const {
    return isp_.tuning().Sensitivity(mode_.size.width, mode_.size.height);
}

void CaptureStream::BeginFlash(const std::optional<Measurement>& unlit,
                               const std::optional<Measurement>& lit) {
    Discard();
    std::optional<Isp3A::FlashExposure> flash;
    if (raw_ && unlit.has_value() && lit.has_value()) {
        flash = isp_3a_.MeterFlash(unlit->stats, unlit->exposure, lit->stats, lit->exposure,
                                   isp_.tuning().flash_ratio);
    }
    const int64_t old_frame_ns = FrameNs();
    if (flash.has_value()) {
        LOG(INFO) << "flash: exposure " << flash->exposure << " (" << unlit->exposure
                  << " without, " << lit->exposure << " at torch brightness), white balance "
                  << flash->red_gain << "/" << flash->blue_gain;
        flash->exposure /= Sensitivity();
        unlit_exposure_ = unlit->total_exposure;
    }
    isp_3a_.BeginFlash(flash);
    if (!flash.has_value() || !device_->IsStreaming()) return;
    sensor_history_.Set(SensorState(), Now(CLOCK_MONOTONIC));
    WaitForExposure(old_frame_ns);
}

void CaptureStream::EndFlash() {
    Discard();
    if (unlit_exposure_.has_value()) *unlit_exposure_ /= Sensitivity();
    isp_3a_.EndFlash(std::exchange(unlit_exposure_, std::nullopt));
    if (raw_ && device_->IsStreaming()) {
        sensor_history_.Set(SensorState(), Now(CLOCK_MONOTONIC));
    }
}

int64_t CaptureStream::LineNs() const {
    if (frame_lines_ <= 0) return 0;
    return std::max<int64_t>(1, interval_.ToNanoseconds() / frame_lines_);
}

int64_t CaptureStream::FrameNs() const {
    return interval_.ToNanoseconds() + isp_3a_.extra_lines() * LineNs();
}

SensorHistory::State CaptureStream::SensorState() const {
    return {.exposure_lines = isp_3a_.exposure_lines(),
            .analogue_gain = isp_3a_.params().analogue_gain,
            .frame_duration_ns = FrameNs()};
}

void CaptureStream::Apply3ASettings(const RequestSettings& settings) {
    isp_3a_.SetLocks(settings.ae_lock, settings.awb_lock);
    isp_3a_.SetExposureCompensation(settings.ae_compensation * 0.5 + settings.scene_ev_bias);
    int32_t longest = 0;
    int32_t max_exposure = 0;
    double flicker_period = 0.0;
    if (const int64_t line_ns = LineNs(); line_ns > 0) {
        if (settings.min_frame_rate > 0) {
            const int64_t lines = 1'000'000'000LL / settings.min_frame_rate / line_ns;
            longest = static_cast<int32_t>(lines) - exposure_margin_;
        }
        if (settings.scene_max_exposure_ns.has_value()) {
            max_exposure = std::max<int32_t>(
                    1, static_cast<int32_t>(*settings.scene_max_exposure_ns / line_ns));
        }
        if (settings.mains_hz > 0) {
            // Light brightens twice per period of the mains.
            flicker_period = 1e9 / (2.0 * settings.mains_hz) / line_ns;
        }
    }
    isp_3a_.SetLongestExposure(longest);
    isp_3a_.SetMaxExposure(max_exposure);
    isp_3a_.SetShadowLiftScale(settings.scene_shadow_lift_scale);
    int32_t extra_lines = 0;
    if (const int64_t line_ns = LineNs(); line_ns > 0 && settings.frame_duration_ns.has_value()) {
        extra_lines = std::max<int32_t>(
                0, static_cast<int32_t>(*settings.frame_duration_ns / line_ns) - frame_lines_);
    }
    isp_3a_.SetShortestFrame(extra_lines);
    isp_3a_.SetFlickerPeriod(flicker_period);
    if (settings.ae_region.has_value() && active_array_.width > 0 && active_array_.height > 0) {
        const Rect r = ToCaptureCoordinates(*settings.ae_region, active_array_, active_array_,
                                            mode_.field);
        const double w = static_cast<double>(active_array_.width);
        const double h = static_cast<double>(active_array_.height);
        isp_3a_.SetMeteringRegion(Isp3A::MeteringRegion{
                .x0 = r.x / w,
                .y0 = r.y / h,
                .x1 = (r.x + r.width) / w,
                .y1 = (r.y + r.height) / h,
                .weight = settings.ae_region_only ? 1.0 : Isp3A::MeteringRegion{}.weight,
        });
    } else {
        isp_3a_.SetMeteringRegion(std::nullopt);
    }
    isp_3a_.SetLowLightBoost(
            settings.ae_mode == ANDROID_CONTROL_AE_MODE_ON_LOW_LIGHT_BOOST_BRIGHTNESS_PRIORITY ||
            settings.scene_low_light_boost);
    isp_3a_.SetAwbMode(ToAwbMode(settings.awb_mode));
    if (settings.white_balance.has_value()) {
        isp_3a_.SetWhiteBalance((*settings.white_balance)[0], (*settings.white_balance)[1]);
    }
    isp_3a_.SetLook(settings.look);
    if (raw_ && settings.ae_mode == ANDROID_CONTROL_AE_MODE_OFF) {
        std::optional<int32_t> exposure_lines;
        if (settings.exposure_time_ns.has_value() && frame_lines_ > 0 &&
            interval_.ToNanoseconds() > 0) {
            const int64_t line_ns = LineNs();
            exposure_lines = static_cast<int32_t>(std::lround(
                    static_cast<double>(*settings.exposure_time_ns) / line_ns));
        }
        std::optional<double> analogue_factor;
        if (settings.sensitivity.has_value()) {
            analogue_factor =
                    static_cast<double>(*settings.sensitivity) / CameraDescription::kBaseIso;
        }
        isp_3a_.SetManualExposure(true, exposure_lines, analogue_factor,
                                  settings.post_raw_sensitivity_boost / 100.0);
    } else {
        isp_3a_.SetManualExposure(false);
    }
}

std::optional<int64_t> CaptureStream::WindowExposed(int64_t frame_ns,
                                                    const Rect& window) const {
    const auto exposure = isp_3a_.exposure_lines();
    const Size image = ProcessedSize();
    if (frame_ns <= 0 || frame_lines_ <= 0 || !exposure.has_value() || image.height <= 0) {
        return std::nullopt;
    }
    const int64_t line_ns = LineNs();
    // The timestamp is the end of the readout.
    const int64_t first_row =
            static_cast<int64_t>(frame_size_.height) * std::clamp(window.y, 0, image.height) /
            image.height;
    const int64_t rows_after = frame_size_.height - first_row;
    return frame_ns - (rows_after + *exposure) * line_ns;
}

bool CaptureStream::WantsBurst() const {
    const IspParams& params = isp_3a_.params();
    const auto& curves = params.look.curves;
    return still_burst_ && params.look.denoise &&
           std::all_of(curves.begin(), curves.end(),
                       [](const auto& curve) { return curve.empty(); }) &&
           (force_burst_ || params.analogue_gain * params.digital_gain >= kBurstGain ||
            params.shadow_lift >= kBurstLift);
}

bool CaptureStream::ProcessStill(const CapturedFrame& frame, const SensorHistory::State& sensor,
                                 bool keep_frame, I420Image* image, RawImage* raw) {
    IspParams params = isp_3a_.params();
    params.analogue_gain = sensor.analogue_gain;
    RawImage own;
    RawImage& reference = raw != nullptr ? *raw : own;
    const bool unpacked = isp_.Unpack(*format_, frame, &reference);
    if (keep_frame) {
        return unpacked && isp_.ProcessStill(*format_, reference, params, image, roi_);
    }

    const auto give_back = [&](const CapturedFrame& used) {
        auto queued = device_->QueueFrame(used.index);
        if (!queued.ok()) LOG(WARNING) << queued.error().message();
        return queued.ok();
    };
    bool more = give_back(frame);
    if (!unpacked) return false;

    // Frames are only taken in as long as they come: while large ones do, everything
    // else is slow.
    const int64_t start = Now(CLOCK_MONOTONIC);
    std::vector<RawImage> others;
    std::unique_ptr<FrameMerger> merger;
    if (WantsBurst()) {
        merger = isp_.StartMerger(*format_, reference, params.analogue_gain);
        const auto frames = std::min<int64_t>(
                kBurstFrames, 1 + kMaxBurstNs / std::max<int64_t>(FrameNs(), 1));
        for (int i = 1; i < frames && more; ++i) {
            auto captured = device_->DequeueFrame(kMinFrameTimeout);
            if (!captured.ok()) {
                LOG(WARNING) << captured.error().message();
                break;
            }
            const SensorHistory::State state = sensor_history_.Frame(
                    captured->sequence, captured->timestamp_ns, frame_size_.height * LineNs());
            RawImage other;
            if (state.exposure_lines == sensor.exposure_lines &&
                state.analogue_gain == sensor.analogue_gain &&
                isp_.Unpack(*format_, *captured, &other)) {
                others.push_back(std::move(other));
            }
            more = give_back(*captured);
        }
    }
    const int64_t taken = Now(CLOCK_MONOTONIC);
    std::future<void> stopped;
    if (mode_.size != preview_.mode.size || mode_.fourcc != preview_.mode.fourcc) {
        // The next request most likely needs the other mode. Until then these large
        // frames only keep the memory busy.
        carried_exposure_ = isp_3a_.TotalExposure() * Sensitivity();
        stopped = std::async(std::launch::async, [this] { StopStreaming(); });
    }
    const size_t merged = merger != nullptr ? 1 + others.size() : 1;
    if (merged > 1) {
        for (RawImage& other : others) {
            merger->Add(other);
            other = {};
        }
        merger->Finish(&reference);
    }
    if (stopped.valid()) stopped.get();
    const int64_t averaged = Now(CLOCK_MONOTONIC);
    const bool processed =
            merged > 1 ? isp_.ProcessStill(*format_, reference, *merger, params, image, roi_)
                       : isp_.ProcessStill(*format_, reference, params, image, roi_);
    LOG(DEBUG) << "still capture: " << merged << " frames in " << (taken - start) / 1'000'000
               << " ms, averaged in " << (averaged - taken) / 1'000'000 << " ms, processed in "
               << (Now(CLOCK_MONOTONIC) - averaged) / 1'000'000 << " ms";
    return processed;
}

Result<CaptureStream::Frame> CaptureStream::CaptureFrame(I420Image* image,
                                                         const FrameLight& light, RawImage* raw) {
    if (!format_.has_value() || !device_->IsStreaming()) {
        return Error(EINVAL) << device_->Info().name << ": not streaming";
    }
    const auto timeout = std::max(
            kMinFrameTimeout, std::chrono::milliseconds(3 * FrameNs() / 1'000'000));

    int stale = 0;
    for (int attempt = 0; attempt <= kMaxSkippedFrames; ++attempt) {
        auto frame = device_->DequeueFrame(timeout);
        if (!frame.ok()) return frame.error();

        const int64_t line_ns = LineNs();
        const int64_t readout_ns = frame_size_.height * line_ns;
        const int64_t latch_ns =
                line_ns > 0 ? std::min(readout_ns + kSensorLatchMarginNs, FrameNs()) : readout_ns;
        const SensorHistory::State sensor =
                raw_ && frame->timestamp_ns > 0
                        ? sensor_history_.Frame(frame->sequence, frame->timestamp_ns, latch_ns)
                        : SensorState();

        const int64_t exposed_ns =
                sensor.exposure_lines.has_value() && line_ns > 0 && frame->timestamp_ns > 0
                        ? frame->timestamp_ns -
                                  (frame_size_.height + *sensor.exposure_lines) * line_ns
                        : 0;
        const bool unlit = frame->timestamp_ns < light.not_before_ns ||
                           (exposed_ns > 0 && exposed_ns < light.exposed_after_ns);
        if (frame->timestamp_ns > 0 && unlit && stale++ < kMaxStaleFrames) {
            if (auto queued = device_->QueueFrame(frame->index); !queued.ok()) {
                if (queued.error().code().value() == ENODEV) return queued.error();
                LOG(WARNING) << queued.error().message();
            }
            --attempt;
            continue;
        }

        const bool settling =
                settle_frames_ > 0 ||
                (frame->timestamp_ns > 0 && frame->timestamp_ns <= settled_after_ns_ &&
                 stale++ < kMaxStaleFrames);
        if (settling) {
            if (settle_frames_ > 0) --settle_frames_;
            if (auto queued = device_->QueueFrame(frame->index); !queued.ok()) {
                if (queued.error().code().value() == ENODEV) return queued.error();
                LOG(WARNING) << queued.error().message();
            }
            --attempt;
            continue;
        }

        if (frame->sequence % frame_step_ != 0) {
            if (auto queued = device_->QueueFrame(frame->index); !queued.ok()) {
                if (queued.error().code().value() == ENODEV) return queued.error();
                LOG(WARNING) << queued.error().message();
            }
            --attempt;
            continue;
        }

        if (light.exposed) light.exposed();

        // The hardware ISP's images do not need the raw frames.
        const auto measure_interval =
                std::max(1u, static_cast<uint32_t>(std::lround(FrameRate() / kMeasureRate)));
        const bool skip_measuring = IsFast() && hardware_images_ && !roi_.has_value() &&
                                    image != nullptr && raw == nullptr && !light.exposed &&
                                    !low_bits_.low_bits.empty() &&
                                    frame->sequence % measure_interval != 0;
        const bool focus =
                !skip_measuring && af_.available() && af_frames_ && active_array_.width > 0 && !light.exposed;
        const Rect window =
                focus ? ToCaptureCoordinates(af_region_, active_array_, ProcessedSize(),
                                             mode_.field)
                      : Rect{};
        bool measured = false;
        if (focus && raw_) {
            // From the raw frame: the lens moves on before the ISP runs.
            const auto sharpness =
                    isp_.FocusMeasure(*format_, *frame, isp_3a_.params(), window);
            if (sharpness.has_value()) {
                af_.Update(*sharpness, frame->timestamp_ns, FrameNs(),
                           Now(CLOCK_MONOTONIC), WindowExposed(frame->timestamp_ns, window),
                           BuildSceneHint(isp_.stats(), isp_3a_.ae_settled()));
                measured = true;
            }
        }
        ExposureState exposure;
        if (raw_) {
            exposure.valid = true;
            if (sensor.exposure_lines.has_value() && line_ns > 0) {
                exposure.exposure_time_ns = *sensor.exposure_lines * line_ns;
            }
            if (sensor.frame_duration_ns > 0) {
                exposure.frame_duration_ns = sensor.frame_duration_ns;
            }
            exposure.sensitivity = std::max<int32_t>(
                    CameraDescription::kBaseIso,
                    static_cast<int32_t>(std::lround(CameraDescription::kBaseIso *
                                                     sensor.analogue_gain)));
            exposure.post_raw_sensitivity_boost = std::clamp<int32_t>(
                    static_cast<int32_t>(std::lround(100.0 * isp_3a_.params().digital_gain)), 100,
                    800);
            exposure.low_light_boost_active = isp_3a_.low_light_boost_active();
            exposure.analogue_gain = sensor.analogue_gain;
            exposure.red_gain = isp_3a_.params().red_gain;
            exposure.blue_gain = isp_3a_.params().blue_gain;
            exposure.look = isp_3a_.params().look;
            exposure.shadow_lift = isp_3a_.params().shadow_lift;
            if (!still_quality_) {
                exposure.shadow_lift = CurveLift(exposure.shadow_lift, sensor.analogue_gain,
                                                 isp_.tuning().noise);
            }
        }
        const std::optional<Rect> roi = roi_;
        bool converted = false;
        bool measured_frame = false;
        if (hardware_images_ && !roi.has_value() && image != nullptr) {
            const HardwareImage hw = ReadHardwareImage(frame->timestamp_ns, image);
            converted = hw == HardwareImage::kOk;
            hardware_failures_ = hw == HardwareImage::kFailed ? hardware_failures_ + 1 : 0;
            if (hardware_failures_ >= kMaxHardwareFailures) {
                LOG(ERROR) << "the hardware ISP delivers no images, using the software ISP";
                hardware_images_ = false;
                DropHardwareIsp();
            }
            if (converted && !skip_measuring) {
                converted = isp_.Analyze(*format_, *frame, isp_3a_.params(), &low_bits_);
                measured_frame = converted;
            }
            if (converted) {
                hardware_isp_->CorrectShadows(low_bits_, image, !skip_measuring);
                // Changes apply from the next frame on.
                if (const IspParams* params =
                            hardware_isp_->ParamsAt(frame->timestamp_ns - FrameNs())) {
                    exposure.red_gain = params->red_gain;
                    exposure.blue_gain = params->blue_gain;
                    exposure.look = params->look;
                    exposure.shadow_lift = CurveLift(params->shadow_lift, params->analogue_gain,
                                                     isp_.tuning().noise);
                }
            }
        }
        bool given_back = false;
        if (image == nullptr) {
            SkipHardwareImages();
            converted = raw_ && isp_.Analyze(*format_, *frame, isp_3a_.params());
            measured_frame = converted;
        } else if (still_quality_) {
            converted = isp_.Analyze(*format_, *frame, isp_3a_.params());
            measured_frame = converted;
            given_back = converted && raw == nullptr && !light.exposed &&
                         frame->timestamp_ns > 0;
            converted = converted && ProcessStill(*frame, sensor, !given_back, image, raw);
        } else if (!converted) {
            converted = raw_ ? isp_.Process(*format_, *frame, isp_3a_.params(), image, roi)
                             : ConvertToI420(*format_, *frame, image);
            measured_frame = raw_ && converted;
        }
        if (raw != nullptr && !(still_quality_ && image != nullptr)) {
            converted = converted && isp_.Unpack(*format_, *frame, raw);
        }
        std::optional<Measurement> measurement;
        if (measured_frame) {
            if (sensor.exposure_lines.has_value()) {
                const double exposure =
                        *sensor.exposure_lines * sensor.analogue_gain * Sensitivity();
                measurement = {isp_.stats(), exposure,
                               exposure * isp_3a_.params().digital_gain, exposed_ns};
            }
            isp_3a_.Update(isp_.stats());
            sensor_history_.Set(SensorState(), Now(CLOCK_MONOTONIC));
        }
        exposure.ae_settled = !raw_ || isp_3a_.ae_settled();
        exposure.awb_settled = !raw_ || isp_3a_.awb_settled();
        if (hardware_isp_.has_value()) hardware_isp_->Apply(isp_3a_.params());
        if (converted && focus && !measured && image != nullptr) {
            af_.Update(FocusMeasure(*image, MapRegionFor(af_region_, roi, image->size())),
                       frame->timestamp_ns, FrameNs(), Now(CLOCK_MONOTONIC));
        }
        int64_t timestamp = Now(CLOCK_BOOTTIME);
        if (frame->timestamp_ns > 0) {
            // V4L2 uses CLOCK_MONOTONIC, Android CLOCK_BOOTTIME.
            timestamp = frame->timestamp_ns + (timestamp - Now(CLOCK_MONOTONIC));
        }

        if (!given_back) {
            if (auto queued = device_->QueueFrame(frame->index); !queued.ok()) {
                if (queued.error().code().value() == ENODEV) return queued.error();
                LOG(WARNING) << queued.error().message();
            }
        }
        if (converted) {
            return Frame{timestamp, frame->timestamp_ns, exposure, std::move(measurement), roi,
                         image != nullptr ? image->size() : Size{}};
        }
    }
    return Error(EIO) << device_->Info().name << ": no usable frame";
}

Result<int64_t> CaptureStream::Capture(I420Image* image, const FrameLight& light, RawImage* raw) {
    if (raw != nullptr || light.exposed) {
        Discard();
    } else {
        Settle();
    }
    std::optional<Result<Frame>> ready = std::exchange(prefetched_, std::nullopt);
    if (ready.has_value() && ready->ok()) {
        const int64_t age = Now(CLOCK_MONOTONIC) - (*ready)->monotonic_ns;
        if ((*ready)->monotonic_ns <= 0 || (*ready)->monotonic_ns < light.not_before_ns ||
            age > static_cast<int64_t>(2 + Backlog() + frame_step_) * FrameNs() || (*ready)->roi != roi_) {
            ready.reset();
        } else {
            std::swap(*image, next_);
        }
    }
    if (!ready.has_value()) ready = CaptureFrame(image, light, raw);
    if (!ready->ok()) return ready->error();

    focus_ = {.state = af_.state(), .moving = af_.moving(), .distance = af_.distance()};
    exposure_ = (*ready)->exposure;
    measurement_ = std::move((*ready)->measurement);
    frame_roi_ = (*ready)->roi;
    image_size_ = (*ready)->size;
    if (prefetch_ && af_frames_) {
        pending_ = std::async(std::launch::async, [this] { return CaptureFrame(&next_, {}); });
    }
    return (*ready)->timestamp_ns;
}

Result<void> CaptureStream::Meter() {
    Discard();
    auto frame = CaptureFrame(nullptr, {});
    if (!frame.ok()) return frame.error();
    focus_ = {.state = af_.state(), .moving = af_.moving(), .distance = af_.distance()};
    exposure_ = frame->exposure;
    measurement_ = std::move(frame->measurement);
    return {};
}

void CaptureStream::Stop() {
    Discard();
    StopStreaming();
}

}  // namespace aidl::android::hardware::camera::mainline
