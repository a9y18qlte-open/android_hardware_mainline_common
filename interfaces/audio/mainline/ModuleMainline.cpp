/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "MainlineAudio_Module"

#include "ModuleMainline.h"

#include <algorithm>
#include <map>
#include <mutex>

#include <Log.h>
#include <Utils.h>
#include <aidl/android/hardware/audio/core/BnTelephony.h>
#include <android-base/file.h>
#include <core-impl/utils.h>

#include "alsa/AlsaMixer.h"
#include "alsa/AlsaPcm.h"
#include "passthrough/Eld.h"
#include "passthrough/Encoder.h"
#include "passthrough/Format.h"
#include "routing/ConfigurationBuilder.h"

namespace aidl::android::hardware::audio::core::mainline {

using ::aidl::android::hardware::audio::common::isBitPositionFlagSet;
using ::aidl::android::hardware::audio::common::SinkMetadata;
using ::aidl::android::hardware::audio::common::SourceMetadata;
using ::aidl::android::media::audio::common::AudioDevice;
using ::aidl::android::media::audio::common::AudioDeviceDescription;
using ::aidl::android::media::audio::common::AudioDeviceType;
using ::aidl::android::media::audio::common::AudioFormatDescription;
using ::aidl::android::media::audio::common::AudioIoFlags;
using ::aidl::android::media::audio::common::AudioOffloadInfo;
using ::aidl::android::media::audio::common::AudioOutputFlags;
using ::aidl::android::media::audio::common::AudioPort;
using ::aidl::android::media::audio::common::AudioPortConfig;
using ::aidl::android::media::audio::common::AudioPortExt;
using ::aidl::android::media::audio::common::AudioProfile;
using ::aidl::android::media::audio::common::Int;
using ::aidl::android::media::audio::common::MicrophoneInfo;

namespace {

bool IsUsbDevicePort(const AudioPort& port) {
    return port.ext.getTag() == AudioPortExt::Tag::device &&
           port.ext.get<AudioPortExt::Tag::device>().device.type.connection ==
                   AudioDeviceDescription::CONNECTION_USB;
}

bool IsHdmiDevicePort(const AudioPort& port) {
    return port.ext.getTag() == AudioPortExt::Tag::device &&
           port.flags.getTag() == AudioIoFlags::Tag::output &&
           port.ext.get<AudioPortExt::Tag::device>().device.type.connection ==
                   AudioDeviceDescription::CONNECTION_HDMI;
}

// Creates the HdmiControl of a head on one of the inventory's cards. Safe to
// call from any thread: the inventory does not change and HeadStates is
// thread safe.
passthrough::HdmiControlFactory MakeHdmiControlFactory(
        const Properties& properties, std::shared_ptr<routing::DeviceInventory> inventory,
        std::shared_ptr<passthrough::HeadStates> head_states) {
    std::map<int, std::optional<bool>> hbr_overrides;
    for (const alsa::CardInfo& card : inventory->cards()) {
        hbr_overrides[card.index] = properties.ForCard(card.id, card.index, card.name).hbr;
    }
    return [inventory = std::move(inventory), head_states = std::move(head_states),
            hbr_overrides = std::move(hbr_overrides)](
                   const routing::Endpoint& head) -> std::unique_ptr<passthrough::HdmiControl> {
        const auto& cards = inventory->cards();
        const auto card = std::find_if(cards.begin(), cards.end(),
                                       [&head](const auto& c) { return c.index == head.card; });
        if (card == cards.end()) return nullptr;
        const auto hbr = hbr_overrides.find(head.card);
        return passthrough::CreateHdmiControl(
                *card, head, head_states, hbr != hbr_overrides.end() ? hbr->second : std::nullopt);
    };
}

std::vector<passthrough::EncodedFormat> ParseFormatList(const std::vector<std::string>& names) {
    std::vector<passthrough::EncodedFormat> formats;
    for (const std::string& name : names) {
        if (const auto format = passthrough::EncodedFormatFromString(name); format.has_value()) {
            if (*format != passthrough::EncodedFormat::kIec61937 &&
                !passthrough::Encoder::CanPack(*format)) {
                LOG(WARNING) << "hdmi.passthrough_formats: \"" << name
                             << "\" needs the ffmpeg_passthrough build option, ignored";
                continue;
            }
            formats.push_back(*format);
        } else {
            LOG(WARNING) << "hdmi.passthrough_formats: unknown format \"" << name << "\"";
        }
    }
    return formats;
}

}  // namespace

std::shared_ptr<ModuleMainline> ModuleMainline::Create(const Properties& properties) {
    std::shared_ptr<routing::DeviceInventory> inventory =
            routing::DeviceInventory::Discover(properties);
    std::unique_ptr<Configuration> config = routing::BuildConfiguration(*inventory, properties);
    return ndk::SharedRefBase::make<ModuleMainline>(std::move(config), properties,
                                                    std::move(inventory));
}

ModuleMainline::ModuleMainline(std::unique_ptr<Configuration>&& config,
                               const Properties& properties,
                               std::shared_ptr<routing::DeviceInventory> inventory)
    : Module(Type::DEFAULT, std::move(config)),
      properties_(properties),
      inventory_(std::move(inventory)),
      routing_(std::make_shared<routing::RoutingController>(inventory_)),
      pcm_arbiter_(std::make_shared<routing::PcmArbiter>()),
      mic_muted_(std::make_shared<std::atomic<bool>>(false)),
      output_configs_(std::make_shared<dsp::OutputConfigs>()),
      fast_output_port_id_(FindFastOutputPort()),
      head_states_(std::make_shared<passthrough::HeadStates>()),
      hdmi_control_factory_(MakeHdmiControlFactory(properties_, inventory_, head_states_)),
      forced_passthrough_formats_(ParseFormatList(properties.hdmi_passthrough_formats)),
      passthrough_port_id_(FindMixPort(routing::kPassthroughOutputMixPort)),
      fast_periods_(std::make_shared<FastPeriods>()) {
    LOG(INFO) << __func__ << ": module ready";
}

int32_t ModuleMainline::FindMixPort(const char* name) {
    for (const AudioPort& port : getConfig().ports) {
        if (port.name == name && port.ext.getTag() == AudioPortExt::Tag::mix) return port.id;
    }
    return 0;
}

int32_t ModuleMainline::FindFastOutputPort() {
    const int32_t id = FindMixPort(routing::kPrimaryOutputMixPort);
    auto& ports = getConfig().ports;
    const auto port = findById<AudioPort>(ports, id);
    if (port == ports.end() || port->flags.getTag() != AudioIoFlags::Tag::output) return 0;
    return isBitPositionFlagSet(port->flags.get<AudioIoFlags::Tag::output>(),
                                AudioOutputFlags::FAST)
                   ? id
                   : 0;
}

StreamDeps ModuleMainline::MakeStreamDeps() const {
    return StreamDeps{.inventory = inventory_,
                      .routing = routing_,
                      .pcm_arbiter = pcm_arbiter_,
                      .mic_muted = mic_muted_,
                      .make_hdmi_control = hdmi_control_factory_,
                      .output_configs = output_configs_,
                      .fast_periods = fast_periods_};
}

// --- Optional sub-interfaces -------------------------------------------------

namespace {

std::vector<std::string> PlaybackMixerElementsFor(const routing::DeviceInventory& inventory,
                                                  const routing::Endpoint* endpoint) {
    std::vector<std::string> elements;
    if (endpoint == nullptr || endpoint->ucm_device.empty()) return elements;
    const ucm::UcmManager* ucm = inventory.UcmForCard(endpoint->card);
    if (ucm == nullptr) return elements;
    const ucm::UcmDevice* dev = ucm->FindDevice(endpoint->ucm_device);
    if (dev == nullptr) return elements;
    if (!dev->playback_mixer_elem.empty()) elements.push_back(dev->playback_mixer_elem);
    if (!dev->playback_master_elem.empty() &&
        dev->playback_master_elem != dev->playback_mixer_elem) {
        elements.push_back(dev->playback_master_elem);
    }
    return elements;
}

std::vector<std::string> CaptureMixerElementsFor(const routing::DeviceInventory& inventory,
                                                 const routing::Endpoint* endpoint) {
    std::vector<std::string> elements;
    if (endpoint == nullptr || endpoint->ucm_device.empty()) return elements;
    ucm::UcmManager* ucm = inventory.UcmForCard(endpoint->card);
    if (ucm == nullptr) return elements;
    for (const char* key : {"CaptureMixerElem", "CaptureMasterElem"}) {
        if (auto val = ucm->GetValue(std::string(key) + "/" + endpoint->ucm_device);
            val.has_value() && !val->empty()) {
            elements.push_back(*val);
        }
    }
    return elements;
}

}  // namespace

struct ModuleMainline::VoiceSession {
    VoiceSession(alsa::PcmDeviceInfo pcm, std::shared_ptr<routing::DeviceInventory> inventory,
                 std::shared_ptr<routing::RoutingController> routing)
        : voice_pcm_(std::move(pcm)),
          inventory_(std::move(inventory)),
          routing_(std::move(routing)) {}

    ~VoiceSession() {
        std::lock_guard<std::mutex> lock(mu_);
        StopLocked();
    }

    void SetMode(::aidl::android::media::audio::common::AudioMode new_mode) {
        std::lock_guard<std::mutex> lock(mu_);
        mode_ = new_mode;
        UpdatePcmLocked();
    }

    ::aidl::android::media::audio::common::AudioMode GetMode() {
        std::lock_guard<std::mutex> lock(mu_);
        return mode_;
    }

    void SetVolume(float v) {
        std::lock_guard<std::mutex> lock(mu_);
        volume_ = std::clamp(v, 0.0f, 1.0f);
        if (active_rx_ != nullptr || pcm_rx_ != nullptr || pcm_tx_ != nullptr) {
            ApplyVolumeLocked();
        }
    }

    void SetMicMute(bool m) {
        std::lock_guard<std::mutex> lock(mu_);
        mic_muted_ = m;
        if (active_tx_ != nullptr || pcm_tx_ != nullptr) {
            ApplyMicMuteLocked();
        }
    }

    void UpdateEndpoints(const routing::Endpoint* new_rx, const routing::Endpoint* new_tx) {
        std::lock_guard<std::mutex> lock(mu_);
        const bool route_changed = (new_rx != active_rx_) || (new_tx != active_tx_);
        // Hostless voice drivers bind RX/TX back-end ports at PCM startup;
        // close before switching UCM mixers so UpdatePcmLocked() rebinds the
        // new port.
        if (route_changed && (pcm_rx_ || pcm_tx_)) {
            StopPcmLocked();
        }
        if (new_rx != active_rx_) {
            RestoreVolumeLocked();
            if (active_rx_) routing_->Release(*active_rx_);
            active_rx_ = new_rx;
            if (active_rx_) {
                LOG(INFO) << "VoiceSession: routing RX -> " << active_rx_->name
                          << " (UCM: " << active_rx_->ucm_device << ")";
                routing_->Acquire(*active_rx_);
            }
        }
        if (new_tx != active_tx_) {
            UnmuteLocked();
            if (active_tx_) routing_->Release(*active_tx_);
            active_tx_ = new_tx;
            if (active_tx_) {
                LOG(INFO) << "VoiceSession: routing TX <- " << active_tx_->name
                          << " (UCM: " << active_tx_->ucm_device << ")";
                routing_->Acquire(*active_tx_);
            }
        }
        UpdatePcmLocked();
        if (active_rx_ != nullptr) ApplyVolumeLocked();
        if (active_tx_ != nullptr) ApplyMicMuteLocked();
    }

  private:
    void ApplyVolumeLocked() {
        const int card = active_rx_ != nullptr ? active_rx_->card : voice_pcm_.card;
        std::vector<alsa::SavedVolume> changed = alsa::SetPlaybackVolume(
                card, PlaybackMixerElementsFor(*inventory_, active_rx_), volume_);
        // Only the first change of an element shows its value from before the call.
        for (alsa::SavedVolume& volume : changed) {
            const bool known = std::any_of(
                    saved_volume_.begin(), saved_volume_.end(), [&](const alsa::SavedVolume& v) {
                        return v.element == volume.element && v.index == volume.index;
                    });
            if (!known) saved_volume_.push_back(std::move(volume));
        }
        saved_card_ = card;
    }

    // The call volume goes to mixer controls that playback uses as well.
    void RestoreVolumeLocked() {
        alsa::RestorePlaybackVolume(saved_card_, saved_volume_);
        saved_volume_.clear();
    }

    void UnmuteLocked() {
        if (active_tx_ == nullptr || !mic_muted_) return;
        alsa::SetCaptureMute(active_tx_->card, CaptureMixerElementsFor(*inventory_, active_tx_),
                             false);
    }

    void ApplyMicMuteLocked() {
        const int card = active_tx_ != nullptr ? active_tx_->card : voice_pcm_.card;
        alsa::SetCaptureMute(card, CaptureMixerElementsFor(*inventory_, active_tx_), mic_muted_);
    }

    void UpdatePcmLocked() {
        const bool want_pcm = (active_rx_ != nullptr || active_tx_ != nullptr ||
                               mode_ == ::aidl::android::media::audio::common::AudioMode::IN_CALL);
        if (want_pcm && !pcm_rx_ && !pcm_tx_) {
            const std::string hw = voice_pcm_.HwName();
            pcm_rx_ = alsa::OpenHostlessVoice(hw, SND_PCM_STREAM_PLAYBACK);
            pcm_tx_ = alsa::OpenHostlessVoice(hw, SND_PCM_STREAM_CAPTURE);
        } else if (!want_pcm && (pcm_rx_ || pcm_tx_)) {
            StopPcmLocked();
        }
    }

    void StopPcmLocked() {
        if (!pcm_tx_ && !pcm_rx_) return;
        pcm_tx_.reset();
        pcm_rx_.reset();
        LOG(INFO) << "VoiceSession: stopped hostless PCM " << voice_pcm_.HwName();
    }

    void StopLocked() {
        StopPcmLocked();
        RestoreVolumeLocked();
        if (active_rx_) {
            routing_->Release(*active_rx_);
            active_rx_ = nullptr;
        }
        UnmuteLocked();
        if (active_tx_) {
            routing_->Release(*active_tx_);
            active_tx_ = nullptr;
        }
    }

    const alsa::PcmDeviceInfo voice_pcm_;
    const std::shared_ptr<routing::DeviceInventory> inventory_;
    const std::shared_ptr<routing::RoutingController> routing_;
    std::mutex mu_;
    ::aidl::android::media::audio::common::AudioMode mode_ =
            ::aidl::android::media::audio::common::AudioMode::NORMAL;
    float volume_ = 1.0f;
    bool mic_muted_ = false;
    // What the call volume replaced, to put back when the call leaves the device.
    std::vector<alsa::SavedVolume> saved_volume_;
    int saved_card_ = 0;
    const routing::Endpoint* active_rx_ = nullptr;
    const routing::Endpoint* active_tx_ = nullptr;
    alsa::PcmHandle pcm_rx_;
    alsa::PcmHandle pcm_tx_;
};

namespace {

class TelephonyMainline final : public BnTelephony {
  public:
    explicit TelephonyMainline(std::shared_ptr<ModuleMainline::VoiceSession> session,
                               std::function<void()> on_mode_changed)
        : session_(std::move(session)), on_mode_changed_(std::move(on_mode_changed)) {}

    ndk::ScopedAStatus getSupportedAudioModes(
            std::vector<::aidl::android::media::audio::common::AudioMode>* _aidl_return) override {
        using ::aidl::android::media::audio::common::AudioMode;
        *_aidl_return = {AudioMode::NORMAL, AudioMode::RINGTONE, AudioMode::IN_CALL,
                         AudioMode::IN_COMMUNICATION};
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus switchAudioMode(
            ::aidl::android::media::audio::common::AudioMode in_mode) override {
        LOG(INFO) << "TelephonyMainline::switchAudioMode: " << toString(in_mode);
        if (session_) session_->SetMode(in_mode);
        if (on_mode_changed_) on_mode_changed_();
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus setTelecomConfig(const TelecomConfig& in_config,
                                        TelecomConfig* _aidl_return) override {
        std::lock_guard<std::mutex> lock(mu_);
        if (in_config.voiceVolume.has_value()) {
            const float v = in_config.voiceVolume->value;
            if (v < TelecomConfig::VOICE_VOLUME_MIN || v > TelecomConfig::VOICE_VOLUME_MAX) {
                return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
            }
            config_.voiceVolume = in_config.voiceVolume;
            if (session_) session_->SetVolume(v);
        }
        if (in_config.ttyMode != TelecomConfig::TtyMode::UNSPECIFIED) {
            config_.ttyMode = in_config.ttyMode;
        }
        if (in_config.isHacEnabled.has_value()) {
            config_.isHacEnabled = in_config.isHacEnabled;
        }
        *_aidl_return = config_;
        return ndk::ScopedAStatus::ok();
    }

  private:
    std::shared_ptr<ModuleMainline::VoiceSession> session_;
    std::function<void()> on_mode_changed_;
    std::mutex mu_;
    TelecomConfig config_{
            .voiceVolume =
                    ::aidl::android::media::audio::common::Float{TelecomConfig::VOICE_VOLUME_MAX},
            .ttyMode = TelecomConfig::TtyMode::OFF,
            .isHacEnabled = ::aidl::android::media::audio::common::Boolean{false}};
};

}  // namespace

ndk::ScopedAStatus ModuleMainline::getTelephony(std::shared_ptr<ITelephony>* _aidl_return) {
    if (!voice_session_ && inventory_->voice_pcm().has_value()) {
        voice_session_ =
                std::make_shared<VoiceSession>(*inventory_->voice_pcm(), inventory_, routing_);
    }
    if (!voice_session_) {
        *_aidl_return = nullptr;
        return ndk::ScopedAStatus::ok();
    }
    if (!telephony_) {
        telephony_ = ndk::SharedRefBase::make<TelephonyMainline>(
                voice_session_, [this]() { SyncTelephonyPatches(); });
    }
    *_aidl_return = telephony_;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus ModuleMainline::getBluetooth(std::shared_ptr<IBluetooth>* _aidl_return) {
    // Bluetooth is served by the dedicated "bluetooth" module instance.
    *_aidl_return = nullptr;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus ModuleMainline::getBluetoothA2dp(std::shared_ptr<IBluetoothA2dp>* _aidl_return) {
    *_aidl_return = nullptr;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus ModuleMainline::getBluetoothLe(std::shared_ptr<IBluetoothLe>* _aidl_return) {
    *_aidl_return = nullptr;
    return ndk::ScopedAStatus::ok();
}

// --- Volume / mute -----------------------------------------------------------

// Master volume and mute are global to the module while the cards behind it
// are many and heterogeneous; the framework applies both in the digital domain
// when the HAL reports them as unsupported, which is exact and consistent.

ndk::ScopedAStatus ModuleMainline::getMasterMute(bool* /*_aidl_return*/) {
    LOG(DEBUG) << __func__ << ": not supported, handled by the framework";
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus ModuleMainline::setMasterMute(bool /*in_mute*/) {
    LOG(DEBUG) << __func__ << ": not supported, handled by the framework";
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus ModuleMainline::getMasterVolume(float* /*_aidl_return*/) {
    LOG(DEBUG) << __func__ << ": not supported, handled by the framework";
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus ModuleMainline::setMasterVolume(float /*in_volume*/) {
    LOG(DEBUG) << __func__ << ": not supported, handled by the framework";
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus ModuleMainline::getMicMute(bool* _aidl_return) {
    *_aidl_return = mic_muted_->load(std::memory_order_relaxed);
    LOG(DEBUG) << __func__ << ": " << *_aidl_return;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus ModuleMainline::setMicMute(bool in_mute) {
    // Applied by the input streams: captured data is replaced by silence.
    LOG(INFO) << __func__ << ": " << in_mute;
    mic_muted_->store(in_mute, std::memory_order_relaxed);
    if (voice_session_) {
        voice_session_->SetMicMute(in_mute);
    }
    return ndk::ScopedAStatus::ok();
}

void ModuleMainline::SyncTelephonyPatches() {
    if (!voice_session_) {
        if (inventory_->voice_pcm().has_value()) {
            voice_session_ =
                    std::make_shared<VoiceSession>(*inventory_->voice_pcm(), inventory_, routing_);
        } else {
            return;
        }
    }

    auto find_port_cfg = [this](int32_t cfg_id) -> const AudioPortConfig* {
        for (const auto& cfg : getConfig().portConfigs) {
            if (cfg.id == cfg_id) return &cfg;
        }
        return nullptr;
    };

    const routing::Endpoint* rx_sink = nullptr;
    const routing::Endpoint* tx_source = nullptr;
    const routing::Endpoint* primary_out_sink = nullptr;
    const bool in_call = (voice_session_->GetMode() ==
                          ::aidl::android::media::audio::common::AudioMode::IN_CALL);

    for (const auto& patch : getConfig().patches) {
        for (const int32_t src_id : patch.sourcePortConfigIds) {
            const AudioPortConfig* src = find_port_cfg(src_id);
            if (!src) continue;
            if (src->ext.getTag() == AudioPortExt::Tag::device) {
                const auto src_type = src->ext.get<AudioPortExt::Tag::device>().device.type.type;
                if (src_type == AudioDeviceType::IN_TELEPHONY_RX) {
                    for (const int32_t sink_id : patch.sinkPortConfigIds) {
                        if (const AudioPortConfig* sink = find_port_cfg(sink_id)) {
                            rx_sink = inventory_->FindByPortId(sink->portId);
                        }
                    }
                }
            } else if (src->ext.getTag() == AudioPortExt::Tag::mix && !primary_out_sink) {
                for (const int32_t sink_id : patch.sinkPortConfigIds) {
                    if (const AudioPortConfig* sink = find_port_cfg(sink_id)) {
                        if (const routing::Endpoint* ep = inventory_->FindByPortId(sink->portId)) {
                            primary_out_sink = ep;
                        }
                    }
                }
            }
        }
        for (const int32_t sink_id : patch.sinkPortConfigIds) {
            const AudioPortConfig* sink = find_port_cfg(sink_id);
            if (!sink || sink->ext.getTag() != AudioPortExt::Tag::device) continue;
            const auto sink_type = sink->ext.get<AudioPortExt::Tag::device>().device.type.type;
            if (sink_type == AudioDeviceType::OUT_TELEPHONY_TX) {
                for (const int32_t src_id : patch.sourcePortConfigIds) {
                    if (const AudioPortConfig* src = find_port_cfg(src_id)) {
                        tx_source = inventory_->FindByPortId(src->portId);
                    }
                }
            }
        }
    }

    // In IN_CALL mode, Android often routes the voice call by updating the
    // primary_out patch (Earpiece <-> Speaker <-> Headphones) rather than
    // creating dedicated IN_TELEPHONY_RX / OUT_TELEPHONY_TX patches. Follow
    // primary_out for RX and hold the default microphone for TX.
    if (in_call) {
        if (!rx_sink) {
            rx_sink = primary_out_sink;
        }
        if (!rx_sink) {
            for (const auto& ep : inventory_->endpoints()) {
                if (!ep.is_input && ep.device.type.type == AudioDeviceType::OUT_SPEAKER_EARPIECE) {
                    rx_sink = &ep;
                    break;
                }
            }
        }
        if (!tx_source) {
            for (const auto& ep : inventory_->endpoints()) {
                if (ep.is_input && ep.is_default) {
                    tx_source = &ep;
                    break;
                }
            }
        }
    }

    voice_session_->UpdateEndpoints(rx_sink, tx_source);
}

ndk::ScopedAStatus ModuleMainline::setAudioPatch(const AudioPatch& in_requested,
                                                 AudioPatch* _aidl_return) {
    ndk::ScopedAStatus status = Module::setAudioPatch(in_requested, _aidl_return);
    if (status.isOk()) {
        SyncTelephonyPatches();
    }
    return status;
}

ndk::ScopedAStatus ModuleMainline::resetAudioPatch(int32_t in_patchId) {
    ndk::ScopedAStatus status = Module::resetAudioPatch(in_patchId);
    if (status.isOk()) {
        SyncTelephonyPatches();
    }
    return status;
}

ndk::ScopedAStatus ModuleMainline::getSupportedPlaybackRateFactors(
        SupportedPlaybackRateFactors* /*_aidl_return*/) {
    LOG(DEBUG) << __func__ << ": not supported";
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus ModuleMainline::setAudioPortConfig(const AudioPortConfig& in_requested,
                                                      AudioPortConfig* out_suggested,
                                                      bool* _aidl_return) {
    AudioPortConfig request = in_requested;
    // Module validates a non-null `gain` against the port's gain controllers
    // and rejects the whole request when the port has none. Our ports have no
    // gain controllers (volume is applied by the framework), and the framework
    // sometimes carries a placeholder gain without any value over from an
    // earlier config. Such a placeholder asks for nothing, so drop it instead
    // of failing the stream open that depends on this config.
    if (request.gain.has_value() && request.gain->values.empty()) {
        auto& ports = getConfig().ports;
        const int32_t port_id = request.portId != 0 ? request.portId : [&] {
            auto& configs = getConfig().portConfigs;
            const auto it = findById<AudioPortConfig>(configs, request.id);
            return it != configs.end() ? it->portId : 0;
        }();
        const auto port = findById<AudioPort>(ports, port_id);
        if (port != ports.end() && port->gains.empty()) request.gain = std::nullopt;
    }
    if (request.id == 0 && passthrough_port_id_ != 0 && request.portId == passthrough_port_id_) {
        CompletePassthroughProbe(&request);
    }
    return Module::setAudioPortConfig(request, out_suggested, _aidl_return);
}

// The policy learns the formats of a dynamic mix port by opening it once with
// an empty configuration, then asking for the port (updateAudioProfiles()).
// Module answers such a request with a suggestion that is not applied, and
// for a DIRECT port with a non-PCM (here: unset) format neither libaudiohal
// (Hal2AidlMapper) nor the policy retries, so the probe fails and the formats
// never reach the policy. Apply the first profile instead; the policy closes
// the probe and reopens with a configuration of its choice.
void ModuleMainline::CompletePassthroughProbe(AudioPortConfig* request) {
    if (request->format.has_value() || request->channelMask.has_value() ||
        request->sampleRate.has_value()) {
        return;
    }
    auto& ports = getConfig().ports;
    const auto port = findById<AudioPort>(ports, passthrough_port_id_);
    if (port == ports.end() || port->profiles.empty()) return;
    const AudioProfile& profile = port->profiles.front();
    if (profile.channelMasks.empty() || profile.sampleRates.empty()) return;
    request->format = profile.format;
    request->channelMask = profile.channelMasks.front();
    request->sampleRate = Int{.value = profile.sampleRates.front()};
    LOG(INFO) << __func__ << ": answering the probe of \"" << port->name << "\" with "
              << profile.format.toString();
}

// --- Streams -----------------------------------------------------------------

ndk::ScopedAStatus ModuleMainline::createInputStream(StreamContext&& context,
                                                     const SinkMetadata& sink_metadata,
                                                     const std::vector<MicrophoneInfo>& microphones,
                                                     std::shared_ptr<StreamIn>* result) {
    return createStreamInstance<StreamInMainline>(result, std::move(context), sink_metadata,
                                                  microphones, MakeStreamDeps());
}

ndk::ScopedAStatus ModuleMainline::createOutputStream(
        StreamContext&& context, const SourceMetadata& source_metadata,
        const std::optional<AudioOffloadInfo>& offload_info, std::shared_ptr<StreamOut>* result) {
    if (offload_info.has_value()) {
        LOG(ERROR) << __func__ << ": compressed offload is not supported";
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    return createStreamInstance<StreamOutMainline>(result, std::move(context), source_metadata,
                                                   offload_info, MakeStreamDeps());
}

ndk::ScopedAStatus ModuleMainline::calculateBufferSizeFrames(const AudioFormatDescription& format,
                                                             const AudioIoFlags& flags,
                                                             int32_t latency_ms,
                                                             int32_t sample_rate,
                                                             int32_t* buffer_size_frames) {
    // Module only sizes PCM buffers.
    if (const auto frames = passthrough::BufferSizeFrames(format, latency_ms, sample_rate);
        frames.has_value()) {
        *buffer_size_frames = *frames;
        return ndk::ScopedAStatus::ok();
    }
    return Module::calculateBufferSizeFrames(format, flags, latency_ms, sample_rate,
                                             buffer_size_frames);
}

int32_t ModuleMainline::getNominalLatencyMs(const AudioPortConfig& port_config) {
    // The buffer size, and with it whether AudioFlinger runs a FastMixer on
    // the output, follows from this latency.
    if (fast_output_port_id_ != 0 && port_config.portId == fast_output_port_id_) {
        return properties_.fast_latency_ms;
    }
    return properties_.latency_ms;
}

// --- External devices --------------------------------------------------------

ndk::ScopedAStatus ModuleMainline::populateConnectedDevicePort(AudioPort* audio_port,
                                                               int32_t /*next_port_id*/) {
    if (audio_port->ext.getTag() != AudioPortExt::Tag::device) {
        LOG(ERROR) << __func__ << ": port " << audio_port->id << " is not a device port";
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    const AudioDevice& device = audio_port->ext.get<AudioPortExt::Tag::device>().device;
    const bool is_input = audio_port->flags.getTag() ==
                          ::aidl::android::media::audio::common::AudioIoFlags::input;

    if (IsUsbDevicePort(*audio_port)) {
        // The framework tells us which ALSA card / device the USB accessory
        // became; probe it for what it can do.
        auto endpoint = inventory_->MakeUsbEndpoint(device, is_input);
        if (!endpoint.has_value()) {
            LOG(ERROR) << __func__ << ": USB device " << device.toString() << " can not be used";
            return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
        }
        audio_port->profiles = endpoint->profiles;
        LOG(INFO) << __func__ << ": USB port " << audio_port->id << " -> " << endpoint->ToString();
        return ndk::ScopedAStatus::ok();
    }

    // Wired headphones, HDMI, ...: the template is backed by a fixed ALSA path
    // whose capabilities were probed at start-up. At this point `audio_port`
    // still carries the id of the template.
    const routing::Endpoint* endpoint = inventory_->FindByPortId(audio_port->id);
    if (endpoint == nullptr) {
        LOG(ERROR) << __func__ << ": no endpoint behind template port " << audio_port->id;
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    const bool is_hdmi_template = endpoint->role == routing::DeviceRole::kHdmi;
    endpoint = inventory_->SelectHdmiEndpoint(*endpoint);
    audio_port->profiles = endpoint->profiles;
    if (is_hdmi_template) {
        // The PCM device is narrowed by the sink's ELD when it is opened, so
        // ask it now: what was probed at start-up may be from another sink, or
        // none. A busy device keeps the earlier answer.
        std::optional<alsa::HwCapabilities> fresh;
        if (!endpoint->IsNull()) {
            fresh = alsa::QueryCapabilities(endpoint->pcm_name, SND_PCM_STREAM_PLAYBACK);
        }
        if (fresh.has_value()) {
            audio_port->profiles = inventory_->ProfilesFromProbe(*endpoint, *fresh);
        }
        if (passthrough_port_id_ != 0) {
            // A new sink, or the same one plugged in again: give high bit rate
            // another chance.
            if (head_states_->ClearHbrFailures()) {
                LOG(INFO) << __func__ << ": HDMI connected, forgetting high bit rate refusals";
            }
            AddPassthroughProfiles(*endpoint, fresh.has_value() ? *fresh : endpoint->caps,
                                   audio_port);
        }
    }
    LOG(INFO) << __func__ << ": port " << audio_port->id << " connected -> "
              << endpoint->ToString();
    return ndk::ScopedAStatus::ok();
}

passthrough::SinkCapabilities ModuleMainline::ResolveSinkCapabilities(
        passthrough::HdmiControl& control) const {
    if (!forced_passthrough_formats_.empty()) {
        return passthrough::SinkCapabilities::FromFormatList(forced_passthrough_formats_);
    }
    if (const auto eld = control.ReadEld(); eld.has_value()) {
        if (auto caps = passthrough::ParseEld(*eld); caps.has_value()) return *caps;
    }
    return passthrough::SinkCapabilities{};
}

void ModuleMainline::AddPassthroughProfiles(const routing::Endpoint& head,
                                            const alsa::HwCapabilities& caps,
                                            AudioPort* audio_port) {
    // Without a control there is nothing to offer, but IEC 61937 still goes
    // in: the passthrough mix port must not stay without profiles (see
    // UpdatePassthroughMixPort()), and opening it then fails cleanly.
    passthrough::SinkCapabilities sink;
    bool hbr = false;
    std::string control_description = "no passthrough controls";
    if (auto control = hdmi_control_factory_(head); control != nullptr) {
        sink = ResolveSinkCapabilities(*control);
        hbr = control->Hbr().support == passthrough::HbrSupport::kSupported;
        control_description = control->Describe();
    }
    passthrough::PcmLimits limits;
    const passthrough::PcmLimits* pcm = nullptr;
    if (!head.IsNull() && !caps.IsEmpty()) {
        limits = {.rates = {caps.rates.begin(), caps.rates.end()},
                  .max_channels = caps.max_channels};
        pcm = &limits;
    }
    const std::vector<AudioProfile> profiles = passthrough::PassthroughProfiles(sink, hbr, pcm);
    audio_port->profiles.insert(audio_port->profiles.end(), profiles.begin(), profiles.end());
    audio_port->ext.get<AudioPortExt::Tag::device>().encodedFormats =
            passthrough::EncodedFormatsOf(profiles);
    LOG(INFO) << __func__ << ": " << control_description << ", sink " << sink.ToString() << ", pcm "
              << (pcm != nullptr ? std::to_string(pcm->max_channels) + " channels, " +
                                           std::to_string(pcm->rates.size()) + " rates"
                                 : std::string("unknown"))
              << ", " << profiles.size() << " passthrough profile(s)";
}

void ModuleMainline::UpdatePassthroughMixPort(const AudioPort& hdmi_port, bool connected) {
    auto& ports = getConfig().ports;
    const auto port = findById<AudioPort>(ports, passthrough_port_id_);
    if (port == ports.end()) return;
    port->profiles.clear();
    if (connected) {
        // Encoded formats only: listing PCM here would let AudioFlinger's
        // own IEC 61937 wrapper (SpdifStreamOut) reopen the port as PCM,
        // which the HAL could not tell from real PCM.
        for (const AudioProfile& profile : hdmi_port.profiles) {
            if (passthrough::FromAidl(profile.format).has_value())
                port->profiles.push_back(profile);
        }
        // Also when populateConnectedDevicePort() did not run (connection
        // simulation): a routable mix port left without profiles would get
        // all of the device's, PCM included, from Module.
        if (port->profiles.empty()) {
            port->profiles = passthrough::PassthroughProfiles(passthrough::SinkCapabilities{},
                                                              false /*hbr*/);
        }
    }
    LOG(INFO) << __func__ << ": \"" << port->name << "\" has " << port->profiles.size()
              << " profile(s)";
}

void ModuleMainline::onExternalDeviceConnectionChanged(const AudioPort& audio_port,
                                                       bool connected) {
    // Runs before Module copies the connected device's profiles into the
    // routable mix ports that have none, so a filled passthrough port is left
    // alone, and Module does not clear it on disconnection either.
    if (passthrough_port_id_ != 0 && IsHdmiDevicePort(audio_port)) {
        UpdatePassthroughMixPort(audio_port, connected);
    }
    if (!connected || !IsUsbDevicePort(audio_port)) return;
    // A freshly plugged USB card comes up with whatever mixer state the
    // firmware has, often muted. Bring it into a usable state, like the
    // example HAL's UsbAlsaMixerControl does.
    if (!properties_.mixer_init) return;
    const bool is_input =
            audio_port.flags.getTag() == ::aidl::android::media::audio::common::AudioIoFlags::input;
    auto endpoint = inventory_->MakeUsbEndpoint(
            audio_port.ext.get<AudioPortExt::Tag::device>().device, is_input);
    if (!endpoint.has_value()) return;
    alsa::MixerInitOptions options;
    options.playback_percent = properties_.mixer_playback_percent;
    options.capture_percent = properties_.mixer_capture_percent;
    options.toggle_switches = properties_.mixer_toggle;
    alsa::InitializeMixer(endpoint->card, options);
}

// --- Debugging ---------------------------------------------------------------

std::string ModuleMainline::DumpState() const {
    std::string text = "Mainline audio HAL\n";
    text += "Properties: " + properties_.ToString() + "\n";
    text += inventory_->Dump();
    text += routing_->Dump();
    text += pcm_arbiter_->Dump();
    return text;
}

binder_status_t ModuleMainline::dump(int fd, const char** args, uint32_t num_args) {
    ::android::base::WriteStringToFd(DumpState(), fd);
    return Module::dump(fd, args, num_args);
}

}  // namespace aidl::android::hardware::audio::core::mainline
