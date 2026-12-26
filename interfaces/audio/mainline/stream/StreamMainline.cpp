/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "MainlineAudio_Stream"

#include "stream/StreamMainline.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <thread>

#include <Log.h>
#include <Utils.h>
#include <error/Result.h>
#include <error/expected_utils.h>
#include <fmq/EventFlag.h>

#include "alsa/AlsaError.h"
#include "alsa/AlsaFormat.h"

namespace aidl::android::hardware::audio::core::mainline {

using ::aidl::android::hardware::audio::common::isBitPositionFlagSet;
using ::aidl::android::hardware::audio::common::SinkMetadata;
using ::aidl::android::hardware::audio::common::SourceMetadata;
using ::aidl::android::media::audio::common::AudioChannelLayout;
using ::aidl::android::media::audio::common::AudioDevice;
using ::aidl::android::media::audio::common::AudioDeviceDescription;
using ::aidl::android::media::audio::common::AudioIoFlags;
using ::aidl::android::media::audio::common::AudioOffloadInfo;
using ::aidl::android::media::audio::common::AudioOutputFlags;
using ::aidl::android::media::audio::common::MicrophoneInfo;

namespace {

bool HasFastFlag(const AudioIoFlags& flags) {
    return flags.getTag() == AudioIoFlags::Tag::output &&
           isBitPositionFlagSet(flags.get<AudioIoFlags::Tag::output>(), AudioOutputFlags::FAST);
}

std::unique_ptr<passthrough::PassthroughSink> MakePassthroughSink(const StreamDeps& deps,
                                                                  const StreamContext& context,
                                                                  bool is_input) {
    if (is_input) return nullptr;
    const auto format = passthrough::FromAidl(context.getFormat());
    if (!format.has_value()) return nullptr;
    return std::make_unique<passthrough::PassthroughSink>(
            passthrough::PassthroughSink::Config{
                    .format = *format,
                    .content_rate = static_cast<uint32_t>(context.getSampleRate()),
                    .channels = alsa::ChannelCount(context.getChannelLayout()),
                    .latency_ms = context.getNominalLatencyMs()},
            deps.make_hdmi_control);
}

// The speaker position of each channel of `layout`, in interleaved order:
// positional masks list their channels by ascending bit.
std::vector<dsp::Role> RolesOf(const AudioChannelLayout& layout) {
    const unsigned int channels = alsa::ChannelCount(layout);
    if (layout.getTag() != AudioChannelLayout::layoutMask) {
        return std::vector<dsp::Role>(channels, dsp::Role::kOther);
    }
    std::vector<dsp::Role> roles;
    const int32_t mask = layout.get<AudioChannelLayout::layoutMask>();
    for (int bit = 0; bit < 32; ++bit) {
        const int32_t channel = 1 << bit;
        if ((mask & channel) == 0) continue;
        switch (channel) {
            case AudioChannelLayout::CHANNEL_FRONT_LEFT:
                roles.push_back(dsp::Role::kFrontLeft);
                break;
            case AudioChannelLayout::CHANNEL_FRONT_RIGHT:
                roles.push_back(dsp::Role::kFrontRight);
                break;
            case AudioChannelLayout::CHANNEL_FRONT_CENTER:
                roles.push_back(dsp::Role::kCenter);
                break;
            case AudioChannelLayout::CHANNEL_LOW_FREQUENCY:
                roles.push_back(dsp::Role::kLfe);
                break;
            case AudioChannelLayout::CHANNEL_BACK_LEFT:
                roles.push_back(dsp::Role::kRearLeft);
                break;
            case AudioChannelLayout::CHANNEL_BACK_RIGHT:
                roles.push_back(dsp::Role::kRearRight);
                break;
            case AudioChannelLayout::CHANNEL_SIDE_LEFT:
                roles.push_back(dsp::Role::kSideLeft);
                break;
            case AudioChannelLayout::CHANNEL_SIDE_RIGHT:
                roles.push_back(dsp::Role::kSideRight);
                break;
            default:
                roles.push_back(dsp::Role::kOther);
                break;
        }
    }
    return roles;
}

// How often a direct stream checks whether the mixed stream it pre-empted
// has let go of the device.
constexpr auto kYieldPollInterval = std::chrono::milliseconds(5);

constexpr auto kFirstPcmRetry = std::chrono::milliseconds(20);
constexpr auto kMaxPcmRetry = std::chrono::milliseconds(2000);

// The framework can queue input removal behind the output's one-second
// AUDIO_BECOMING_NOISY delay. Bound the gap if the route never changes.
constexpr auto kUsbInputDisconnectGrace = std::chrono::seconds(2);

std::shared_ptr<routing::PcmArbiter::Client> MakeArbiterClient(const StreamDeps& deps,
                                                               const StreamContext& context,
                                                               size_t buffer_size_frames) {
    const AudioIoFlags flags = context.getFlags();
    if (deps.pcm_arbiter == nullptr || flags.getTag() != AudioIoFlags::Tag::output) return nullptr;
    const bool direct =
            isBitPositionFlagSet(flags.get<AudioIoFlags::Tag::output>(), AudioOutputFlags::DIRECT);
    const int rate = context.getSampleRate();
    const int32_t burst_ms =
            rate > 0 ? static_cast<int32_t>(buffer_size_frames * 1000 / static_cast<size_t>(rate))
                     : 0;
    return std::make_shared<routing::PcmArbiter::Client>(
            std::string(direct ? "direct" : "mixed") + " output (mix handle " +
                    std::to_string(context.getMixPortHandle()) + ")",
            direct ? routing::PcmArbiter::Priority::kDirect : routing::PcmArbiter::Priority::kMixed,
            burst_ms);
}

}  // namespace

// A patch can be reset without a subsequent flush or burst. Wake the reader
// to retire the old microphone even when the client stops sending commands.
// Leave command consumption, replies and state transitions to the AIDL worker.
class StreamMainline::InputWorker final : public StreamInWorker {
  public:
    static CreateInstance Creator(StreamMainline* stream) {
        return [stream](StreamContext* context, DriverInterface* driver) {
            return new InputWorker(context, driver, stream);
        };
    }

    InputWorker(StreamContext* context, DriverInterface* driver, StreamMainline* stream)
        : StreamInWorker(context, driver), stream_(stream) {}

    void setIsConnected(bool connected) override {
        StreamInWorker::setIsConnected(connected);
        std::lock_guard guard(stream_->lock_);
        if (events_ != nullptr && events_->wake(kRouteChanged) != ::android::OK) {
            LOG(ERROR) << "Failed to wake capture worker for route change";
        }
    }

  private:
    // MessageQueueBase::writeBlocking uses FMQ_NOT_EMPTY (bit 1). Bit 0
    // belongs to writers waiting for space. No route command enters the FMQ.
    static constexpr uint32_t kCommandAvailable = 1u << 1;
    static constexpr uint32_t kRouteChanged = 1u << 2;
    using EventFlag = ::android::hardware::EventFlag;

    std::string init() override {
        if (auto error = StreamInWorkerLogic::init(); !error.empty()) return error;
        if (EventFlag::createEventFlag(mContext->getCommandMQ()->getEventFlagWord(), &events_) !=
            ::android::OK) {
            return "Cannot wait for capture route changes";
        }
        return {};
    }

    Status cycle() override {
        Status status = Status::ABORT;
        for (;;) {
            stream_->ApplyPendingEndpoints();
            if (mContext->getCommandMQ()->availableToRead() != 0) {
                status = StreamInWorkerLogic::cycle();
                break;
            }
            uint32_t bits;
            if (events_->wait(kCommandAvailable | kRouteChanged, &bits, 0, true /*retry*/) !=
                ::android::OK) {
                LOG(ERROR) << "Failed to wait for capture commands";
                break;
            }
        }
        if (status == Status::ABORT) mDriver->shutdown();
        if (status != Status::CONTINUE) {
            // Exclude a concurrent Binder wake before onClose unmaps the FMQ.
            std::lock_guard guard(stream_->lock_);
            EventFlag::deleteEventFlag(&events_);
        }
        return status;
    }

    StreamMainline* const stream_;
    EventFlag* events_ = nullptr;
};

StreamMainline::StreamMainline(StreamContext* context, const Metadata& metadata, StreamDeps deps)
    : StreamCommonImpl(
              context, metadata,
              isInput(metadata) ? InputWorker::Creator(this) : getDefaultOutWorkerCreator()),
      deps_(std::move(deps)),
      is_input_(isInput(metadata)),
      frame_size_bytes_(getContext().getFrameSize()),
      buffer_size_frames_(getContext().getBufferSizeInFrames()),
      channel_count_(alsa::ChannelCount(getContext().getChannelLayout())),
      alsa_format_(alsa::ToAlsaFormat(getContext().getFormat())),
      channel_roles_(RolesOf(getContext().getChannelLayout())),
      is_fast_(HasFastFlag(getContext().getFlags())),
      passthrough_(MakePassthroughSink(deps_, getContext(), is_input_)),
      arbiter_client_(MakeArbiterClient(deps_, getContext(), buffer_size_frames_)),
      null_device_(getContext().getSampleRate()) {
    LOG(DEBUG) << Tag() << __func__ << ": format=" << getContext().getFormat().toString()
               << " channels=" << getContext().getChannelLayout().toString()
               << " rate=" << getContext().getSampleRate()
               << " bufferFrames=" << buffer_size_frames_ << " frameSize=" << frame_size_bytes_
               << (is_fast_ ? " fast" : "");
}

StreamMainline::~StreamMainline() {
    cleanupWorker();
    // shutdown() normally releases the routing and the devices; cover the case
    // where the worker never ran.
    ReleaseRouting();
    if (arbiter_client_ != nullptr) deps_.pcm_arbiter->ReleaseAll(*arbiter_client_);
}

// --- Binder thread side ------------------------------------------------------

std::optional<std::vector<routing::Endpoint>> StreamMainline::ResolveEndpoints(
        const ConnectedDevices& devices) {
    std::vector<routing::Endpoint> endpoints;
    for (const AudioDevice& device : devices) {
        if (const routing::Endpoint* e = deps_.inventory->FindByDevice(device); e != nullptr) {
            if (e->is_input != is_input_) {
                LOG(ERROR) << Tag() << __func__ << ": direction mismatch for " << device.toString();
                return std::nullopt;
            }
            endpoints.push_back(*deps_.inventory->SelectHdmiEndpoint(*e));
            continue;
        }
        if (auto usb = deps_.inventory->MakeUsbEndpoint(device, is_input_); usb.has_value()) {
            endpoints.push_back(std::move(*usb));
            continue;
        }
        LOG(ERROR) << Tag() << __func__ << ": no endpoint for device " << device.toString();
        return std::nullopt;
    }
    return endpoints;
}

void StreamMainline::ReleaseRouting() {
    std::vector<routing::Endpoint> released;
    {
        std::lock_guard guard(lock_);
        released.swap(is_input_ ? active_endpoints_ : connected_endpoints_);
        connected_endpoints_.clear();
    }
    for (const auto& endpoint : released) deps_.routing->Release(endpoint);
}

ndk::ScopedAStatus StreamMainline::setConnectedDevices(const ConnectedDevices& devices) {
    if (is_input_ && devices.size() > 1) {
        LOG(ERROR) << Tag() << __func__ << ": input streams support a single device, got "
                   << devices.size();
        return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
    }
    if (passthrough_ != nullptr) {
        // Compressed data only makes sense to an HDMI sink, whose template is
        // the only device the passthrough mix port is routed to.
        for (const AudioDevice& device : devices) {
            const routing::Endpoint* e = deps_.inventory->FindByDevice(device);
            if (devices.size() > 1 || e == nullptr || e->role != routing::DeviceRole::kHdmi) {
                LOG(ERROR) << Tag() << __func__ << ": a passthrough stream only plays to HDMI, not "
                           << device.toString();
                return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
            }
        }
    }
    auto endpoints = ResolveEndpoints(devices);
    if (!endpoints.has_value()) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }

    {
        std::lock_guard guard(lock_);
        // Enable outputs early to let the codec settle. On input, switching
        // sources under a running capture PCM can starve the codec FIFO.
        if (!is_input_) {
            for (const auto& endpoint : *endpoints) deps_.routing->Acquire(endpoint);
            for (const auto& endpoint : connected_endpoints_) deps_.routing->Release(endpoint);
        }
        connected_endpoints_ = std::move(*endpoints);
        endpoints_updated_.store(true, std::memory_order_release);
        LOG(INFO) << Tag() << __func__ << ": routed to " << connected_endpoints_.size()
                  << " endpoint(s)";
        for (const auto& e : connected_endpoints_) LOG(INFO) << Tag() << "  " << e.ToString();
    }
    // Publish the endpoints before the base class notifies the worker.
    return StreamCommonImpl::setConnectedDevices(devices);
}

ndk::ScopedAStatus StreamMainline::setGain(float gain) {
    gain_.store(gain, std::memory_order_relaxed);
    return ndk::ScopedAStatus::ok();
}

// --- Worker thread side ------------------------------------------------------

bool StreamMainline::UsingNullDevice() const {
    return !active_endpoints_.empty() &&
           std::all_of(active_endpoints_.begin(), active_endpoints_.end(),
                       [](const routing::Endpoint& e) { return e.IsNull(); });
}

bool StreamMainline::OnNullPath() const {
    return UsingNullDevice() || (pcms_opened_ && pcms_.empty() && !deferred_endpoints_.empty());
}

bool StreamMainline::InputDisconnected() const {
    // The patch can disappear between the worker's connection check and transfer.
    return is_input_ && (active_endpoints_.empty() || usb_input_deadline_);
}

bool StreamMainline::IsArbitrated(const alsa::PcmIdentity& pcm) const {
    return arbiter_client_ != nullptr && pcm.IsKnown() && pcm.exclusive;
}

bool StreamMainline::IsMixedOutput() const {
    return passthrough_ == nullptr && arbiter_client_ != nullptr &&
           arbiter_client_->priority() == routing::PcmArbiter::Priority::kMixed;
}

alsa::PcmConfig StreamMainline::MakePcmConfig() const {
    alsa::PcmConfig config;
    config.format = alsa_format_.value_or(SND_PCM_FORMAT_S16_LE);
    config.channels = channel_count_;
    config.rate = static_cast<unsigned int>(getContext().getSampleRate());
    if (is_fast_) {
        // One period per burst: once two bursts are queued, a blocking write
        // of the next one returns after one period, which is the cycle the
        // FastMixer expects (it counts a cycle longer than 1.75 periods as an
        // underrun and sleeps after one shorter than half a period).
        config.period_frames = std::max<snd_pcm_uframes_t>(buffer_size_frames_, 64);
    } else {
        // Wake up twice per framework burst.
        config.period_frames = std::max<snd_pcm_uframes_t>(buffer_size_frames_ / 2, 64);
    }
    // Keep two bursts of headroom.
    config.buffer_frames = buffer_size_frames_ * 2;
    return config;
}

std::unique_ptr<dsp::OutputProcessor> StreamMainline::MakeProcessor(const std::string& key) const {
    if (is_input_ || passthrough_ != nullptr || !alsa_format_.has_value() ||
        deps_.output_configs == nullptr) {
        return nullptr;
    }
    const dsp::OutputConfig config = deps_.output_configs->Get(key);
    if (config.IsIdentity() && !deps_.output_configs->ToneFor(key).has_value()) return nullptr;
    auto processor =
            dsp::OutputProcessor::Create(config, channel_roles_, *alsa_format_,
                                         static_cast<unsigned int>(getContext().getSampleRate()));
    if (processor == nullptr) {
        LOG(WARNING) << Tag() << __func__ << ": can not process "
                     << getContext().getFormat().toString() << " for " << key
                     << ", playing it unprocessed";
    }
    return processor;
}

void StreamMainline::ApplyOutputConfigChanges() {
    if (deps_.output_configs == nullptr || is_input_ || passthrough_ != nullptr) return;
    const uint64_t version = deps_.output_configs->version();
    if (version == output_configs_version_) return;
    output_configs_version_ = version;
    for (OpenPcm& open : pcms_) {
        auto processor = MakeProcessor(open.key);
        const unsigned int channels =
                processor != nullptr ? processor->output_channels() : channel_count_;
        if (channels != open.pcm->config().channels) {
            LOG(INFO) << Tag() << __func__ << ": " << open.key << " now takes " << channels
                      << " channels, reopening the devices";
            ClosePcms();
            return;
        }
        open.processor = std::move(processor);
    }
}

bool StreamMainline::AcquirePcm(const routing::Endpoint& endpoint, bool quiet) {
    using Result = routing::PcmArbiter::Result;
    const alsa::PcmIdentity& pcm = endpoint.pcm_identity;
    if (!IsArbitrated(pcm)) return true;
    int32_t timeout_ms = 0;
    Result result = deps_.pcm_arbiter->Acquire(arbiter_client_, pcm, &timeout_ms);
    if (result == Result::kWaitForYield) {
        // The owner notices the request on its next transfer and closes the
        // device; wait for that instead of failing on -EBUSY.
        LOG(INFO) << Tag() << __func__ << ": waiting up to " << timeout_ms << " ms for "
                  << pcm.ToString() << " to be released";
        const auto deadline =
                std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        while (result == Result::kWaitForYield && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(kYieldPollInterval);
            result = deps_.pcm_arbiter->Acquire(arbiter_client_, pcm, &timeout_ms);
        }
        if (result == Result::kWaitForYield) {
            LOG(ERROR) << Tag() << __func__ << ": " << pcm.ToString()
                       << " was not released in time";
            deps_.pcm_arbiter->Release(*arbiter_client_, pcm);
            return false;
        }
    }
    if (result == Result::kGranted) return true;
    if (arbiter_client_->priority() == routing::PcmArbiter::Priority::kMixed) {
        // Not an error for a mixed stream: it plays into the null device until
        // the direct stream is done with the device.
        if (!quiet) {
            LOG(INFO) << Tag() << __func__ << ": " << pcm.ToString()
                      << " is in use by a direct stream, dropping audio for "
                      << endpoint.ToString();
        }
        deferred_endpoints_.push_back({.endpoint = endpoint});
    } else {
        LOG(ERROR) << Tag() << __func__ << ": " << pcm.ToString()
                   << " is in use by another direct stream";
    }
    return false;
}

void StreamMainline::OpenEndpoint(const routing::Endpoint& endpoint, const alsa::PcmConfig& config,
                                  bool reopening, std::chrono::milliseconds retry_delay) {
    const alsa::PcmIdentity& identity = endpoint.pcm_identity;
    // Several endpoints (e.g. speaker and headphones behind one UCM PCM) may
    // share a device, which can only be opened once.
    if (identity.IsKnown() && identity.exclusive &&
        std::any_of(pcms_.begin(), pcms_.end(), [&identity](const OpenPcm& open) {
            return open.endpoint.pcm_identity == identity;
        })) {
        LOG(DEBUG) << Tag() << __func__ << ": " << identity.ToString() << " is already open for "
                   << endpoint.ToString();
        return;
    }
    if (!AcquirePcm(endpoint, reopening /*quiet*/)) return;
    if (endpoint.is_hdmi_head && !is_input_ && IsArbitrated(identity) &&
        deps_.make_hdmi_control != nullptr) {
        // Owning the device, so no passthrough stream is using it: PCM must
        // not go out flagged as non-audio, e.g. after a HAL crash.
        if (auto control = deps_.make_hdmi_control(endpoint); control != nullptr) {
            control->ClearNonAudio();
        }
    }
    const snd_pcm_stream_t direction = is_input_ ? SND_PCM_STREAM_CAPTURE : SND_PCM_STREAM_PLAYBACK;
    std::string key = endpoint.Key();
    std::unique_ptr<dsp::OutputProcessor> processor = MakeProcessor(key);
    alsa::PcmConfig endpoint_config = config;
    if (processor != nullptr) endpoint_config.channels = processor->output_channels();
    alsa::PcmOpenError error;
    auto pcm = alsa::Pcm::Open(endpoint.pcm_name, direction, endpoint_config, &error);
    if (pcm == nullptr) {
        LOG(ERROR) << Tag() << __func__ << ": failed to open " << endpoint.ToString() << ": "
                   << error.ToString();
        if (IsArbitrated(identity)) deps_.pcm_arbiter->Release(*arbiter_client_, identity);
        if (IsMixedOutput() && (reopening || error.IsTransient())) {
            DeferFailedPcm(endpoint, retry_delay);
        }
        return;
    }
    if (is_fast_ && deps_.fast_periods != nullptr) {
        deps_.fast_periods->Set(
                key, FastPeriods::Entry{
                             .burst_frames = static_cast<uint32_t>(buffer_size_frames_),
                             .period_frames = static_cast<uint32_t>(pcm->config().period_frames)});
    }
    if (is_fast_ && pcm->config().period_frames > buffer_size_frames_) {
        // E.g. the Qualcomm q6asm front-end only accepts multiples of 480
        // frames: writes then block for more than a burst.
        LOG(WARNING) << Tag() << __func__ << ": " << pcm->name() << " rounded the period to "
                     << pcm->config().period_frames << " frames, more than the "
                     << buffer_size_frames_ << " frame burst; the FastMixer will underrun";
    }
    // Pcm::Open() hands out a prepared device.
    if (processor != nullptr) {
        LOG(INFO) << Tag() << __func__ << ": processing for " << key << ": "
                  << processor->config().Serialize();
    }
    pcms_.push_back(OpenPcm{.endpoint = endpoint,
                            .pcm = std::move(pcm),
                            .key = std::move(key),
                            .processor = std::move(processor),
                            .retry_delay = retry_delay});
}

bool StreamMainline::OpenPcms() {
    ClosePcms();
    // Read before creating the processors, so that a change while opening is
    // picked up by the next transfer.
    if (deps_.output_configs != nullptr) output_configs_version_ = deps_.output_configs->version();
    const alsa::PcmConfig config = MakePcmConfig();
    for (const routing::Endpoint& endpoint : active_endpoints_) {
        if (endpoint.IsNull()) continue;
        OpenEndpoint(endpoint, config, false /*reopening*/);
        if (is_input_ && !pcms_.empty()) break;  // A capture stream reads from one device only.
    }
    if (pcms_.empty() && deferred_endpoints_.empty()) {
        LOG(ERROR) << Tag() << __func__ << ": no PCM device could be opened for "
                   << active_endpoints_.size() << " endpoint(s)";
        return false;
    }
    pcms_opened_ = true;
    return true;
}

void StreamMainline::YieldRequestedPcms() {
    if (arbiter_client_ == nullptr || !arbiter_client_->TakeYieldRequest()) return;
    for (const alsa::PcmIdentity& identity : deps_.pcm_arbiter->PendingYields(*arbiter_client_)) {
        const auto open = std::find_if(pcms_.begin(), pcms_.end(), [&identity](const OpenPcm& p) {
            return p.endpoint.pcm_identity == identity;
        });
        if (open == pcms_.end()) continue;
        LOG(INFO) << Tag() << __func__ << ": giving " << identity.ToString()
                  << " up to a direct stream";
        pcms_.erase(open);  // Closes the device.
        deps_.pcm_arbiter->Release(*arbiter_client_, identity);
        for (const routing::Endpoint& endpoint : active_endpoints_) {
            if (endpoint.pcm_identity == identity) {
                deferred_endpoints_.push_back({.endpoint = endpoint});
            }
        }
    }
}

void StreamMainline::ReopenDeferredPcms() {
    if (deferred_endpoints_.empty()) return;
    const auto now = std::chrono::steady_clock::now();
    if (std::none_of(deferred_endpoints_.begin(), deferred_endpoints_.end(),
                     [now](const DeferredPcm& p) { return p.retry_at <= now; })) {
        return;
    }
    auto deferred = std::move(deferred_endpoints_);
    deferred_endpoints_.clear();
    const alsa::PcmConfig config = MakePcmConfig();
    for (auto& p : deferred) {
        if (p.retry_at > now) {
            deferred_endpoints_.push_back(std::move(p));
            continue;
        }
        OpenEndpoint(p.endpoint, config, true /*reopening*/, p.retry_delay);
    }
}

void StreamMainline::DeferFailedPcm(const routing::Endpoint& endpoint,
                                    std::chrono::milliseconds retry_delay) {
    // An error returned to StreamOutWorkerLogic permanently stops this
    // stream. Retry once per deadline on the worker, through the arbiter.
    const auto delay = std::clamp(retry_delay * 2, kFirstPcmRetry, kMaxPcmRetry);
    LOG(WARNING) << Tag() << endpoint.pcm_name << ": retrying in " << delay.count() << " ms";
    deferred_endpoints_.push_back({.endpoint = endpoint,
                                   .retry_delay = delay,
                                   .retry_at = std::chrono::steady_clock::now() + delay});
    // A failed ioctl may have blocked for seconds. Do not catch up by
    // consuming the next several seconds of audio at full CPU speed.
    null_running_ = false;
}

void StreamMainline::RetireFailedPcms() {
    std::erase_if(pcms_, [this](const OpenPcm& open) {
        if (open.pcm != nullptr) return false;
        const auto& identity = open.endpoint.pcm_identity;
        if (IsArbitrated(identity)) deps_.pcm_arbiter->Release(*arbiter_client_, identity);
        DeferFailedPcm(open.endpoint, open.retry_delay);
        return true;
    });
    if (OnNullPath()) StartNullDevice();
}

void StreamMainline::StartNullDevice() {
    if (!null_running_) {
        null_device_.Start();
        null_running_ = true;
    }
}

void StreamMainline::ClosePcms() {
    if (passthrough_ != nullptr) passthrough_->Close();
    pcms_.clear();
    deferred_endpoints_.clear();
    pcms_opened_ = false;
    if (arbiter_client_ != nullptr) deps_.pcm_arbiter->ReleaseAll(*arbiter_client_);
}

void StreamMainline::ApplyPendingEndpoints() {
    if (!endpoints_updated_.load(std::memory_order_acquire)) return;
    std::vector<routing::Endpoint> next;
    {
        std::lock_guard guard(lock_);
        next = connected_endpoints_;
        endpoints_updated_.store(false, std::memory_order_relaxed);
    }
    // Close before any UCM operation: enabling a conflicting device can
    // disable the old one. Acquire first to keep a shared route enabled.
    ClosePcms();
    if (is_input_) {
        for (const auto& endpoint : next) deps_.routing->Acquire(endpoint);
        for (const auto& endpoint : active_endpoints_) deps_.routing->Release(endpoint);
    }
    active_endpoints_ = std::move(next);
    usb_input_deadline_.reset();
    null_running_ = false;
}

::android::status_t StreamMainline::EnsurePassthroughReady() {
    if (passthrough_->IsOpen()) return ::android::OK;
    const routing::Endpoint& head = active_endpoints_.front();
    if (head.IsNull() || !AcquirePcm(head, false /*quiet*/)) return ::android::NO_INIT;
    if (!passthrough_->Open(head)) {
        // The framework falls back to decoding the stream itself.
        if (IsArbitrated(head.pcm_identity)) {
            deps_.pcm_arbiter->Release(*arbiter_client_, head.pcm_identity);
        }
        return ::android::NO_INIT;
    }
    return ::android::OK;
}

::android::status_t StreamMainline::EnsureDevicesReady() {
    if (active_endpoints_.empty() || usb_input_deadline_) {
        // Wait for a patch before opening hardware.
        return ::android::OK;
    }
    if (passthrough_ != nullptr) return EnsurePassthroughReady();
    if (UsingNullDevice()) {
        StartNullDevice();
        return ::android::OK;
    }
    YieldRequestedPcms();
    // Nothing open and nothing deferred: (re)try every endpoint, a device
    // that failed to open may work again now.
    if (!pcms_opened_ || (pcms_.empty() && deferred_endpoints_.empty())) {
        if (!OpenPcms()) return ::android::NO_INIT;
    } else {
        ReopenDeferredPcms();
    }
    if (OnNullPath()) {
        StartNullDevice();
        return ::android::OK;
    }
    null_running_ = false;
    // Capture has to be kicked explicitly; playback starts on its own once the
    // start threshold is reached. Only touch devices that are actually idle,
    // resuming from PAUSED lands here too.
    if (is_input_) {
        for (auto& open : pcms_) {
            if (open.pcm->State() == SND_PCM_STATE_PREPARED) open.pcm->Start();
        }
    }
    return ::android::OK;
}

::android::status_t StreamMainline::init(DriverCallbackInterface* /*callback*/) {
    if (passthrough_ != nullptr) {
        const passthrough::PassthroughSink::Config config{
                .format = *passthrough::FromAidl(getContext().getFormat()),
                .content_rate = static_cast<uint32_t>(getContext().getSampleRate()),
                .channels = channel_count_};
        if (!passthrough::PassthroughSink::IsPossible(config)) {
            LOG(ERROR) << Tag() << __func__ << ": no IEC 61937 stream for "
                       << getContext().getFormat().toString() << " at "
                       << getContext().getSampleRate() << " Hz, "
                       << getContext().getChannelLayout().toString();
            return ::android::NO_INIT;
        }
        return ::android::OK;
    }
    if (!alsa_format_.has_value()) {
        LOG(ERROR) << Tag() << __func__ << ": unsupported format "
                   << getContext().getFormat().toString();
        return ::android::NO_INIT;
    }
    if (channel_count_ == 0) {
        LOG(ERROR) << Tag() << __func__ << ": invalid channel layout "
                   << getContext().getChannelLayout().toString();
        return ::android::NO_INIT;
    }
    return ::android::OK;
}

::android::status_t StreamMainline::start() {
    ApplyPendingEndpoints();
    ApplyOutputConfigChanges();
    return EnsureDevicesReady();
}

::android::status_t StreamMainline::standby() {
    ClosePcms();
    null_running_ = false;
    return ::android::OK;
}

::android::status_t StreamMainline::drain(StreamDescriptor::DrainMode /*mode*/) {
    if (is_input_) return ::android::OK;
    if (passthrough_ != nullptr) {
        passthrough_->Drain();
        return ::android::OK;
    }
    if (OnNullPath()) {
        null_device_.Transfer(nullptr, buffer_size_frames_, frame_size_bytes_, false);
        return ::android::OK;
    }
    ResetPcms(true /*drain*/);
    return ::android::OK;
}

::android::status_t StreamMainline::flush() {
    // Input flush enters STANDBY directly. The framework may already have
    // removed the capture route, so preparing the old PCM can fail.
    if (is_input_) return standby();
    if (passthrough_ != nullptr) passthrough_->Flush();
    ResetPcms(false /*drain*/);
    return ::android::OK;
}

void StreamMainline::ResetPcms(bool drain) {
    for (auto& open : pcms_) {
        if (drain) {
            open.pcm->Drain();
        } else {
            open.pcm->Drop();
        }
        if (open.pcm->Prepare() < 0 && IsMixedOutput()) open.pcm.reset();
    }
    if (IsMixedOutput()) RetireFailedPcms();
}

::android::status_t StreamMainline::pause() {
    // Playback is left to run dry (the ring buffer holds at most two bursts),
    // capture keeps filling the hardware buffer and drops on overrun. Both
    // match what the state machine expects from the PAUSED state. Passthrough
    // does the same rather than snd_pcm_pause(): a burst may arrive while
    // PAUSED, and a write to a paused device with a full buffer never returns.
    return ::android::OK;
}

::android::status_t StreamMainline::TransferOutput(void* buffer, size_t frame_count,
                                                   int32_t* latency_ms) {
    const snd_pcm_format_t format = *alsa_format_;
    alsa::ApplyGain(buffer, frame_count, channel_count_, format,
                    gain_.load(std::memory_order_relaxed));
    int32_t latency = 0;
    bool any_ok = false;
    bool retry = false;
    auto write = [&](OpenPcm& open, const void* data) {
        const snd_pcm_sframes_t written = open.pcm->Write(data, frame_count);
        if (written < 0) {
            LOG(WARNING) << Tag() << "TransferOutput: write to " << open.pcm->name()
                         << " failed: " << alsa::ErrorString(static_cast<int>(written));
            if (IsMixedOutput()) {
                open.pcm.reset();
                retry = true;
            }
            return;
        }
        if (open.retry_delay.count() && written > 0) {
            LOG(INFO) << Tag() << "playback recovered on " << open.pcm->name();
            open.retry_delay = {};
        }
        any_ok = true;
        latency = std::max(latency, open.pcm->LatencyMs());
    };
    // Processors read the stream's own channel order, so they go first; they
    // produce the hardware's order themselves.
    for (auto& open : pcms_) {
        if (open.processor == nullptr) continue;
        open.processor->SetTestTone(deps_.output_configs->ToneFor(open.key));
        write(open, open.processor->Process(buffer, frame_count));
    }
    alsa::ReorderChannelsAndroidToAlsa(buffer, frame_count, channel_count_, format,
                                       getContext().getChannelLayout());
    for (auto& open : pcms_) {
        if (open.processor != nullptr) continue;
        write(open, buffer);
    }
    if (retry) RetireFailedPcms();
    if (!any_ok) {
        if (!OnNullPath()) return ::android::INVALID_OPERATION;
        // ALSA may have accepted a prefix. Consume the burst once, without
        // replaying that prefix, applying gain twice or repeating other sinks.
        null_device_.Transfer(nullptr, frame_count, frame_size_bytes_, false);
        latency = null_device_.LatencyMs(buffer_size_frames_);
    }
    *latency_ms = latency;
    return ::android::OK;
}

::android::status_t StreamMainline::TransferDisconnectedInput(void* buffer, size_t frame_count,
                                                              int32_t* latency_ms) {
    *latency_ms = StreamDescriptor::LATENCY_UNKNOWN;
    const int rate = getContext().getSampleRate();
    if (rate <= 0) return ::android::NO_INIT;
    if (usb_input_deadline_) {
        const auto burst = std::chrono::duration<double>(static_cast<double>(frame_count) / rate);
        if (::android::base::boot_clock::now() + burst > *usb_input_deadline_) {
            LOG(ERROR) << Tag() << "USB input still disconnected, giving up";
            return ::android::INVALID_OPERATION;
        }
    }
    // Match StreamInWorkerLogic's disconnected input, including overwriting
    // any partial read. A zero-length reply makes AudioFlinger retry standby.
    StartNullDevice();
    null_device_.Transfer(buffer, frame_count, frame_size_bytes_, true);
    return ::android::OK;
}

::android::status_t StreamMainline::TransferInput(void* buffer, size_t frame_count,
                                                  int32_t* latency_ms) {
    if (InputDisconnected()) return TransferDisconnectedInput(buffer, frame_count, latency_ms);
    alsa::Pcm& pcm = *pcms_.front().pcm;
    const snd_pcm_sframes_t read = pcm.Read(buffer, frame_count);
    if (endpoints_updated_.load(std::memory_order_acquire)) {
        // A route change raced this blocking read. Discard even a partial
        // result from the previous microphone.
        std::memset(buffer, 0, frame_count * frame_size_bytes_);
        *latency_ms = StreamDescriptor::LATENCY_UNKNOWN;
        return ::android::OK;
    }
    if (read < 0) {
        LOG(WARNING) << Tag() << __func__ << ": read from " << pcm.name()
                     << " failed: " << alsa::ErrorString(static_cast<int>(read));
        const auto& connection = pcms_.front().endpoint.device.type.connection;
        if (read != -ENODEV || connection != AudioDeviceDescription::CONNECTION_USB) {
            return ::android::INVALID_OPERATION;
        }
        LOG(WARNING) << Tag() << "USB input disconnected, returning silence for up to "
                     << kUsbInputDisconnectGrace.count() << " s while waiting for a new route";
        usb_input_deadline_ = ::android::base::boot_clock::now() + kUsbInputDisconnectGrace;
        ClosePcms();
        return TransferDisconnectedInput(buffer, frame_count, latency_ms);
    }
    alsa::ReorderChannelsAlsaToAndroid(buffer, frame_count, channel_count_, *alsa_format_,
                                       getContext().getChannelLayout());
    if (deps_.mic_muted != nullptr && deps_.mic_muted->load(std::memory_order_relaxed)) {
        std::memset(buffer, 0, frame_count * frame_size_bytes_);
    }
    *latency_ms = pcm.LatencyMs();
    return ::android::OK;
}

::android::status_t StreamMainline::transfer(void* buffer, size_t frame_count,
                                             size_t* actual_frame_count, int32_t* latency_ms) {
    *actual_frame_count = 0;
    // Routing may have changed underneath a running stream, and a burst may
    // arrive in STANDBY without a preceding start().
    ApplyPendingEndpoints();
    ApplyOutputConfigChanges();
    RETURN_STATUS_IF_ERROR(EnsureDevicesReady());
    if (passthrough_ != nullptr) {
        // Frames of the stream's frame size: bytes for encoded formats.
        if (!passthrough_->Write(buffer, frame_count * frame_size_bytes_, latency_ms)) {
            *latency_ms = StreamDescriptor::LATENCY_UNKNOWN;
            return ::android::INVALID_OPERATION;
        }
        *actual_frame_count = frame_count;
        return ::android::OK;
    }
    if (OnNullPath()) {
        null_device_.Transfer(buffer, frame_count, frame_size_bytes_, is_input_);
        *actual_frame_count = frame_count;
        *latency_ms = null_device_.LatencyMs(buffer_size_frames_);
        return ::android::OK;
    }
    if (pcms_.empty() && !InputDisconnected()) {
        LOG(ERROR) << Tag() << __func__ << ": no PCM device is open";
        *latency_ms = StreamDescriptor::LATENCY_UNKNOWN;
        return ::android::NO_INIT;
    }
    const ::android::status_t status = is_input_ ? TransferInput(buffer, frame_count, latency_ms)
                                                 : TransferOutput(buffer, frame_count, latency_ms);
    if (status != ::android::OK) {
        *latency_ms = StreamDescriptor::LATENCY_UNKNOWN;
        return status;
    }
    *actual_frame_count = frame_count;
    return ::android::OK;
}

::android::status_t StreamMainline::refinePosition(StreamDescriptor::Position* position) {
    // The worker reports UNKNOWN when there is no hardware position.
    if (InputDisconnected() || (is_input_ && endpoints_updated_.load(std::memory_order_acquire))) {
        return ::android::NO_INIT;
    }
    if (passthrough_ != nullptr) {
        // Frames of the content, not the bytes the worker counts.
        position->frames = passthrough_->PresentedFrames(&position->timeNs);
        return ::android::OK;
    }
    if (OnNullPath() || pcms_.empty()) {
        ClampInputPosition(position);
        return ::android::OK;
    }
    const auto pcm_position = pcms_.front().pcm->QueryPosition();
    if (!pcm_position.has_value()) {
        ClampInputPosition(position);
        return ::android::OK;
    }
    if (is_input_) {
        // Frames captured by the hardware = frames handed to the client plus
        // what is still waiting in the ring buffer.
        position->frames += pcm_position->delay_frames;
    } else {
        // Frames presented = frames written minus what is still queued.
        position->frames = std::max<int64_t>(0, position->frames - pcm_position->delay_frames);
    }
    ClampInputPosition(position);
    position->timeNs = pcm_position->time_ns;
    return ::android::OK;
}

void StreamMainline::ClampInputPosition(StreamDescriptor::Position* position) {
    if (!is_input_) return;
    // Standby, pause and flush drop what was queued, which was counted: the
    // position must not go back (VTS checks, clients compute with it).
    position->frames = std::max(position->frames, last_input_frames_);
    last_input_frames_ = position->frames;
}

void StreamMainline::shutdown() {
    ClosePcms();
    null_running_ = false;
    ReleaseRouting();
    active_endpoints_.clear();
}

// --- Concrete streams --------------------------------------------------------

StreamInMainline::StreamInMainline(StreamContext&& context, const SinkMetadata& sink_metadata,
                                   const std::vector<MicrophoneInfo>& microphones, StreamDeps deps)
    : StreamIn(std::move(context), microphones),
      StreamMainline(&mContextInstance, sink_metadata, std::move(deps)) {}

StreamOutMainline::StreamOutMainline(StreamContext&& context, const SourceMetadata& source_metadata,
                                     const std::optional<AudioOffloadInfo>& offload_info,
                                     StreamDeps deps)
    : StreamOut(std::move(context), offload_info),
      StreamMainline(&mContextInstance, source_metadata, std::move(deps)) {}

}  // namespace aidl::android::hardware::audio::core::mainline
