/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "MainlineAudio_AlsaMixer"

#include "alsa/AlsaMixer.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <initializer_list>
#include <map>
#include <mutex>
#include <set>
#include <string_view>

#include <alsa/asoundlib.h>
#include <android-base/logging.h>
#include <android-base/strings.h>

#include "alsa/AlsaError.h"

namespace aidl::android::hardware::audio::core::mainline::alsa {

namespace {

std::string ToLower(std::string_view value) {
    std::string lower(value);
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char c) { return std::tolower(c); });
    return lower;
}

bool ContainsAny(const std::string& lower, std::initializer_list<const char*> needles) {
    return std::any_of(needles.begin(), needles.end(), [&lower](const char* needle) {
        return lower.find(needle) != std::string::npos;
    });
}

// Controls that must not be touched by a generic initialisation.
bool IsBlacklisted(const std::string& lower_name) {
    return ContainsAny(lower_name, {"beep", "loopback", "boost", "analog loopback", "sidetone",
                                    "auto-mute", "auto gain", "agc", "iec958", "spdif", "jack"});
}

// The playback part of an input is its analog loopback into the outputs (HDA
// "Front Mic Playback", AC97 "Line", "CD"). alsactl init mutes it: unmuted, the
// inputs are heard on the outputs, a mic as feedback.
bool IsInputLoopback(const std::string& lower_name) {
    static const std::set<std::string> kInputs = {"line", "line in", "cd", "aux", "phone", "video"};
    if (kInputs.count(lower_name) > 0) return true;
    for (const std::string& word : ::android::base::Split(lower_name, " ")) {
        if (word == "mic" || word == "microphone") return true;
    }
    return false;
}

void MuteLoopback(snd_mixer_elem_t* elem, const std::string& name) {
    if (!snd_mixer_selem_has_playback_switch(elem)) return;
    if (const int err = snd_mixer_selem_set_playback_switch_all(elem, 0); err < 0) {
        LOG(DEBUG) << "  '" << name << "' loopback off: " << ErrorString(err);
    } else {
        LOG(DEBUG) << "  '" << name << "' loopback off";
    }
}

// Without UCM the kernel's auto-mute switches between speakers and headphones;
// whatever disabled it (a run with UCM, alsactl) would leave both playing.
void EnableAutoMute(snd_mixer_elem_t* elem, const std::string& name) {
    if (!snd_mixer_selem_is_enumerated(elem)) return;
    unsigned int item = 0;
    if (snd_mixer_selem_get_enum_item(elem, SND_MIXER_SCHN_MONO, &item) < 0) return;
    char text[64] = {};
    if (snd_mixer_selem_get_enum_item_name(elem, item, sizeof(text), text) < 0) return;
    if (std::string_view(text) != "Disabled" || snd_mixer_selem_get_enum_items(elem) < 2) return;
    if (const int err = snd_mixer_selem_set_enum_item(elem, SND_MIXER_SCHN_MONO, 1); err < 0) {
        LOG(DEBUG) << "  '" << name << "' enable: " << ErrorString(err);
    } else {
        LOG(DEBUG) << "  '" << name << "' enabled";
    }
}

// Opens the simple mixer of a card. Returns nullptr on failure.
MixerHandle OpenMixer(int card) {
    snd_mixer_t* raw = nullptr;
    int err = snd_mixer_open(&raw, 0);
    if (err < 0) {
        LOG(WARNING) << __func__ << ": snd_mixer_open: " << ErrorString(err);
        return nullptr;
    }
    MixerHandle mixer(raw);
    const std::string name = "hw:" + std::to_string(card);
    if ((err = snd_mixer_attach(raw, name.c_str())) < 0) {
        LOG(WARNING) << __func__ << ": snd_mixer_attach(" << name << "): " << ErrorString(err);
        return nullptr;
    }
    if ((err = snd_mixer_selem_register(raw, nullptr, nullptr)) < 0) {
        LOG(WARNING) << __func__ << ": snd_mixer_selem_register: " << ErrorString(err);
        return nullptr;
    }
    if ((err = snd_mixer_load(raw)) < 0) {
        LOG(WARNING) << __func__ << ": snd_mixer_load(" << name << "): " << ErrorString(err);
        return nullptr;
    }
    return mixer;
}

// Loading a mixer reads every control of the card. With more than a thousand of
// them that stalls a change of the audio mode, so the volume and mute setters
// keep one loaded mixer per card.
std::mutex g_mixers_lock;

// The kept mixer of a card with its values brought up to date, or nullptr.
// Needs g_mixers_lock.
snd_mixer_t* KeptMixer(int card) {
    static auto& mixers = *new std::map<int, MixerHandle>;
    MixerHandle& mixer = mixers[card];
    // Reading events fails once the card is gone, and another may take its number.
    if (mixer != nullptr && snd_mixer_handle_events(mixer.get()) < 0) mixer.reset();
    if (mixer == nullptr) mixer = OpenMixer(card);
    return mixer.get();
}

long PercentToValue(long min, long max, int percent) {
    if (max <= min) return max;
    return min + std::lround((max - min) * (std::clamp(percent, 0, 100) / 100.0));
}

// With `toggle`, the switch is turned off first, so that turning it on is a change the card sees.
void InitPlaybackElement(snd_mixer_elem_t* elem, const std::string& name, int percent,
                         bool toggle) {
    if (snd_mixer_selem_has_playback_switch(elem)) {
        if (toggle) {
            if (const int err = snd_mixer_selem_set_playback_switch_all(elem, 0); err < 0) {
                LOG(DEBUG) << "  '" << name << "' playback switch off: " << ErrorString(err);
            }
        }
        if (const int err = snd_mixer_selem_set_playback_switch_all(elem, 1); err < 0) {
            LOG(DEBUG) << "  '" << name << "' playback switch on: " << ErrorString(err);
        } else {
            LOG(DEBUG) << "  '" << name << "' playback switch on";
        }
    }
    if (snd_mixer_selem_has_playback_volume(elem)) {
        long min = 0, max = 0;
        if (snd_mixer_selem_get_playback_volume_range(elem, &min, &max) == 0) {
            const long value = PercentToValue(min, max, percent);
            if (const int err = snd_mixer_selem_set_playback_volume_all(elem, value); err < 0) {
                LOG(DEBUG) << "  '" << name << "' playback volume " << value << ": "
                           << ErrorString(err);
            } else {
                LOG(DEBUG) << "  '" << name << "' playback volume " << value << " [" << min << ".."
                           << max << "]";
            }
        }
    }
}

void InitCaptureElement(snd_mixer_elem_t* elem, const std::string& name, int percent, bool toggle) {
    if (snd_mixer_selem_has_capture_switch(elem)) {
        if (toggle) {
            if (const int err = snd_mixer_selem_set_capture_switch_all(elem, 0); err < 0) {
                LOG(DEBUG) << "  '" << name << "' capture switch off: " << ErrorString(err);
            }
        }
        if (const int err = snd_mixer_selem_set_capture_switch_all(elem, 1); err < 0) {
            LOG(DEBUG) << "  '" << name << "' capture switch on: " << ErrorString(err);
        } else {
            LOG(DEBUG) << "  '" << name << "' capture switch on";
        }
    }
    if (snd_mixer_selem_has_capture_volume(elem)) {
        long min = 0, max = 0;
        if (snd_mixer_selem_get_capture_volume_range(elem, &min, &max) == 0) {
            const long value = PercentToValue(min, max, percent);
            if (const int err = snd_mixer_selem_set_capture_volume_all(elem, value); err < 0) {
                LOG(DEBUG) << "  '" << name << "' capture volume " << value << ": "
                           << ErrorString(err);
            } else {
                LOG(DEBUG) << "  '" << name << "' capture volume " << value << " [" << min << ".."
                           << max << "]";
            }
        }
    }
}

}  // namespace

bool InitializeMixer(int card, const MixerInitOptions& options) {
    MixerHandle mixer = OpenMixer(card);
    if (mixer == nullptr) return false;

    LOG(INFO) << __func__ << ": card " << card << " playback=" << options.playback_percent
              << "% capture=" << options.capture_percent
              << "% toggle_switches=" << options.toggle_switches;
    for (snd_mixer_elem_t* elem = snd_mixer_first_elem(mixer.get()); elem != nullptr;
         elem = snd_mixer_elem_next(elem)) {
        if (!snd_mixer_selem_is_active(elem)) continue;
        const std::string name = snd_mixer_selem_get_name(elem);
        const std::string lower = ToLower(name);
        if (lower == "auto-mute mode") {
            EnableAutoMute(elem, name);
            continue;
        }
        if (IsBlacklisted(lower)) {
            LOG(DEBUG) << "  '" << name << "' skipped";
            continue;
        }
        if (IsInputLoopback(lower)) {
            MuteLoopback(elem, name);
        } else {
            InitPlaybackElement(elem, name, options.playback_percent, options.toggle_switches);
        }
        InitCaptureElement(elem, name, options.capture_percent, options.toggle_switches);
    }
    return true;
}

void SetPlaybackLevelUnity(int card, const std::vector<std::string>& elements) {
    if (elements.empty()) return;
    const std::lock_guard lock(g_mixers_lock);
    snd_mixer_t* mixer = KeptMixer(card);
    if (mixer == nullptr) return;
    snd_mixer_selem_id_t* id = nullptr;
    snd_mixer_selem_id_alloca(&id);
    for (const std::string& name : elements) {
        snd_mixer_selem_id_set_name(id, name.c_str());
        snd_mixer_selem_id_set_index(id, 0);
        snd_mixer_elem_t* elem = snd_mixer_find_selem(mixer, id);
        if (elem == nullptr || !snd_mixer_selem_has_playback_volume(elem)) continue;
        // Without a dB scale nothing says what the maximum is: leave it.
        long min_db = 0, max_db = 0;
        if (snd_mixer_selem_get_playback_dB_range(elem, &min_db, &max_db) < 0 || max_db <= min_db) {
            continue;
        }
        // dB values are in 1/100 dB; round down so that 0 dB is never exceeded.
        const int err = snd_mixer_selem_set_playback_dB_all(elem, std::min(0L, max_db), -1);
        if (err < 0) {
            LOG(WARNING) << __func__ << ": card " << card << " '" << name
                         << "': " << ErrorString(err);
        } else {
            LOG(DEBUG) << __func__ << ": card " << card << " '" << name << "' at unity";
        }
    }
}

namespace {

// Standard alsamixer perceptual cubic volume curve (alsa-utils volume_mapping.c):
// maps normalized [0.0, 1.0] to dB (in 1/100 dB) via 20 * log10(v^3) = 60 * log10(v),
// with 1.0 capped at unity (0 dB) and 0.0 at the element's minimum.
void ApplyElementPlaybackVolume(snd_mixer_elem_t* elem, float clamped, bool allow_raw_fallback) {
    if (!snd_mixer_selem_has_playback_volume(elem)) return;
    long min_db = 0, max_db = 0;
    if (snd_mixer_selem_get_playback_dB_range(elem, &min_db, &max_db) == 0 && max_db > min_db) {
        const long top_db = std::min(0L, max_db);
        long target_db = min_db;
        if (clamped > 0.0f) {
            const double attenuation_mdb = 6000.0 * std::log10(static_cast<double>(clamped));
            target_db = top_db + std::lround(attenuation_mdb);
        }
        snd_mixer_selem_set_playback_dB_all(elem, std::clamp(target_db, min_db, top_db), -1);
        return;
    }
    if (!allow_raw_fallback) return;
    long min_v = 0, max_v = 0;
    if (snd_mixer_selem_get_playback_volume_range(elem, &min_v, &max_v) == 0 && max_v > min_v) {
        const long target = min_v + std::lround((max_v - min_v) * clamped);
        snd_mixer_selem_set_playback_volume_all(elem, std::clamp(target, min_v, max_v));
    }
}

SavedVolume ReadPlaybackVolume(snd_mixer_elem_t* elem) {
    SavedVolume saved{snd_mixer_selem_get_name(elem), snd_mixer_selem_get_index(elem), {}};
    for (int i = 0; i <= SND_MIXER_SCHN_LAST; ++i) {
        const auto channel = static_cast<snd_mixer_selem_channel_id_t>(i);
        long value = 0;
        if (snd_mixer_selem_has_playback_channel(elem, channel) &&
            snd_mixer_selem_get_playback_volume(elem, channel, &value) == 0) {
            saved.channels.emplace_back(i, value);
        }
    }
    return saved;
}

// Applies the volume and, when that moved `elem`, adds its old value to `changed`.
void ApplyAndRemember(snd_mixer_elem_t* elem, float clamped, bool allow_raw_fallback,
                      std::vector<SavedVolume>& changed) {
    SavedVolume before = ReadPlaybackVolume(elem);
    ApplyElementPlaybackVolume(elem, clamped, allow_raw_fallback);
    if (ReadPlaybackVolume(elem).channels != before.channels) {
        changed.push_back(std::move(before));
    }
}

}  // namespace

std::vector<SavedVolume> SetPlaybackVolume(int card, const std::vector<std::string>& elements,
                                           float volume) {
    std::vector<SavedVolume> changed;
    const std::lock_guard lock(g_mixers_lock);
    snd_mixer_t* mixer = KeptMixer(card);
    if (mixer == nullptr) return changed;
    const float clamped = std::clamp(volume, 0.0f, 1.0f);

    if (!elements.empty()) {
        snd_mixer_selem_id_t* id = nullptr;
        snd_mixer_selem_id_alloca(&id);
        for (const std::string& name : elements) {
            snd_mixer_selem_id_set_name(id, name.c_str());
            snd_mixer_selem_id_set_index(id, 0);
            if (snd_mixer_elem_t* elem = snd_mixer_find_selem(mixer, id); elem != nullptr) {
                ApplyAndRemember(elem, clamped, /*allow_raw_fallback=*/true, changed);
            }
        }
        return changed;
    }

    for (snd_mixer_elem_t* elem = snd_mixer_first_elem(mixer); elem != nullptr;
         elem = snd_mixer_elem_next(elem)) {
        if (!snd_mixer_selem_is_active(elem)) continue;
        const std::string lower = ToLower(snd_mixer_selem_get_name(elem));
        if (IsBlacklisted(lower) || IsInputLoopback(lower)) continue;
        ApplyAndRemember(elem, clamped, /*allow_raw_fallback=*/false, changed);
    }
    return changed;
}

void RestorePlaybackVolume(int card, const std::vector<SavedVolume>& saved) {
    if (saved.empty()) return;
    const std::lock_guard lock(g_mixers_lock);
    snd_mixer_t* mixer = KeptMixer(card);
    if (mixer == nullptr) return;

    snd_mixer_selem_id_t* id = nullptr;
    snd_mixer_selem_id_alloca(&id);
    for (const SavedVolume& volume : saved) {
        snd_mixer_selem_id_set_name(id, volume.element.c_str());
        snd_mixer_selem_id_set_index(id, volume.index);
        snd_mixer_elem_t* elem = snd_mixer_find_selem(mixer, id);
        if (elem == nullptr) continue;
        for (const auto& [channel, value] : volume.channels) {
            snd_mixer_selem_set_playback_volume(
                    elem, static_cast<snd_mixer_selem_channel_id_t>(channel), value);
        }
    }
}

void SetCaptureMute(int card, const std::vector<std::string>& elements, bool muted) {
    const std::lock_guard lock(g_mixers_lock);
    snd_mixer_t* mixer = KeptMixer(card);
    if (mixer == nullptr) return;
    const int enabled = muted ? 0 : 1;

    if (!elements.empty()) {
        snd_mixer_selem_id_t* id = nullptr;
        snd_mixer_selem_id_alloca(&id);
        for (const std::string& name : elements) {
            snd_mixer_selem_id_set_name(id, name.c_str());
            snd_mixer_selem_id_set_index(id, 0);
            snd_mixer_elem_t* elem = snd_mixer_find_selem(mixer, id);
            if (elem != nullptr && snd_mixer_selem_has_capture_switch(elem)) {
                snd_mixer_selem_set_capture_switch_all(elem, enabled);
            }
        }
        return;
    }

    for (snd_mixer_elem_t* elem = snd_mixer_first_elem(mixer); elem != nullptr;
         elem = snd_mixer_elem_next(elem)) {
        if (!snd_mixer_selem_is_active(elem)) continue;
        const std::string lower = ToLower(snd_mixer_selem_get_name(elem));
        if (IsBlacklisted(lower)) continue;
        if (snd_mixer_selem_has_capture_switch(elem)) {
            snd_mixer_selem_set_capture_switch_all(elem, enabled);
        }
    }
}

}  // namespace aidl::android::hardware::audio::core::mainline::alsa
