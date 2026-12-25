/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "MainlineCamera_Properties"

#include "Properties.h"

#include <algorithm>
#include <sstream>

#include <android-base/logging.h>
#include <android-base/parsebool.h>
#include <android-base/parseint.h>
#include <android-base/properties.h>
#include <android-base/strings.h>

namespace aidl::android::hardware::camera::mainline {

namespace {

std::string Key(const char* suffix) {
    return std::string(Properties::kPrefix) + suffix;
}

std::optional<bool> ParseOptionalBool(const std::string& value) {
    switch (::android::base::ParseBool(value)) {
        case ::android::base::ParseBoolResult::kTrue:
            return true;
        case ::android::base::ParseBoolResult::kFalse:
            return false;
        case ::android::base::ParseBoolResult::kError:
            break;
    }
    return std::nullopt;
}

std::optional<Facing> ParseFacing(const std::string& value) {
    if (value == "back" || value == "rear") return Facing::kBack;
    if (value == "front") return Facing::kFront;
    return std::nullopt;
}

std::optional<int> ParseRotation(const std::string& value) {
    int rotation;
    if (!::android::base::ParseInt(value, &rotation)) return std::nullopt;
    if (rotation != 0 && rotation != 90 && rotation != 180 && rotation != 270) return std::nullopt;
    return rotation;
}

std::optional<int> ParseBlackLevel(const std::string& value) {
    int level;
    if (!::android::base::ParseInt(value, &level, 0, 65535)) return std::nullopt;
    return level;
}

std::optional<std::string> ParsePath(const std::string& value) {
    if (value.empty() || value[0] != '/') return std::nullopt;
    return value;
}

std::optional<int> ParseOrder(const std::string& value) {
    int order;
    if (!::android::base::ParseInt(value, &order)) return std::nullopt;
    return order;
}

std::optional<std::vector<std::string>> ParseLedNames(const std::string& value) {
    if (value == "none") return std::vector<std::string>{};
    std::vector<std::string> names;
    for (auto& name : ::android::base::Split(value, ",")) {
        name = ::android::base::Trim(name);
        if (name.empty() || name.find('/') != std::string::npos) return std::nullopt;
        names.push_back(std::move(name));
    }
    return names;
}

// Comma separated camera IDs; nothing if one is malformed.
std::vector<int> ParseIds(const std::string& value) {
    std::vector<int> ids;
    if (value.empty()) return ids;
    for (const auto& part : ::android::base::Split(value, ",")) {
        int id;
        if (!::android::base::ParseInt(::android::base::Trim(part), &id, 0)) {
            LOG(WARNING) << "ignoring invalid camera IDs \"" << value << "\"";
            return {};
        }
        ids.push_back(id);
    }
    return ids;
}

// Sets `field` from the property `key` of the selector at `prefix` with
// `parse`, unless a more specific selector already set it.
template <typename T>
void Merge(std::optional<T>* field, const std::string& prefix, const char* key,
           const std::function<std::string(const std::string&)>& get,
           std::optional<T> (*parse)(const std::string&)) {
    if (field->has_value()) return;
    const std::string name = prefix + key;
    const std::string value = get(name);
    if (value.empty()) return;
    *field = parse(value);
    if (!field->has_value()) {
        LOG(WARNING) << "ignoring invalid value \"" << value << "\" of " << name;
    }
}

}  // namespace

Properties Properties::Load() {
    using ::android::base::GetBoolProperty;
    using ::android::base::GetIntProperty;

    Properties props;
    props.default_internal = GetBoolProperty(Key("default_internal"), props.default_internal);
    props.wait_internal_count = std::clamp(
            GetIntProperty(Key("wait_internal_count"), props.wait_internal_count), 0, 64);
    props.wait_internal_ms =
            std::clamp(GetIntProperty(Key("wait_internal_ms"), props.wait_internal_ms), 0, 60000);
    props.external_id_offset = std::clamp(
            GetIntProperty(Key("external_id_offset"), props.external_id_offset), 1, 100000);
    props.facing_by_resolution =
            GetBoolProperty(Key("facing_by_resolution"), props.facing_by_resolution);
    props.include_ir = GetBoolProperty(Key("include_ir"), props.include_ir);
    props.prefer_rgb = GetBoolProperty(Key("prefer_rgb"), props.prefer_rgb);
    props.advertise_rgb = GetBoolProperty(Key("advertise_rgb"), props.advertise_rgb);
    props.software_isp = GetBoolProperty(Key("software_isp"), props.software_isp);
    props.hardware_isp = GetBoolProperty(Key("hardware_isp"), props.hardware_isp);
    props.face_detection = GetBoolProperty(Key("face_detection"), props.face_detection);
    props.mains_hz = GetIntProperty(Key("mains_hz"), props.mains_hz) == 60 ? 60 : 50;
    props.mbus_jpeg = GetBoolProperty(Key("mbus_jpeg"), props.mbus_jpeg);
    props.logical_lenses = ParseIds(::android::base::GetProperty(Key("logical.lenses"), ""));
    props.logical_replaces_main =
            GetBoolProperty(Key("logical.replaces_main"), props.logical_replaces_main);
    props.verbose_logging = GetBoolProperty(Key("log.verbose"), props.verbose_logging);

    LOG(INFO) << "loaded properties: " << props.ToString();
    return props;
}

std::string Properties::ToString() const {
    std::ostringstream os;
    os << "default_internal=" << default_internal << " wait_internal_count=" << wait_internal_count
       << " wait_internal_ms=" << wait_internal_ms << " external_id_offset=" << external_id_offset
       << " facing_by_resolution=" << facing_by_resolution << " include_ir=" << include_ir
       << " prefer_rgb=" << prefer_rgb << " advertise_rgb=" << advertise_rgb
       << " software_isp=" << software_isp
       << " hardware_isp=" << hardware_isp << " face_detection=" << face_detection
       << " mains_hz=" << mains_hz
       << " mbus_jpeg=" << mbus_jpeg
       << " logical.lenses=" << ::android::base::Join(logical_lenses, ",")
       << " logical.replaces_main=" << logical_replaces_main
       << " log.verbose=" << verbose_logging;
    return os.str();
}

Properties::DeviceProperties Properties::LoadDeviceProperties(
        const std::vector<std::string>& selectors,
        const std::function<std::string(const std::string&)>& get) {
    DeviceProperties merged;
    for (const std::string& selector : selectors) {
        if (selector.empty()) continue;
        const std::string prefix = std::string(kPrefix) + "device." + selector + ".";
        Merge(&merged.enabled, prefix, "enabled", get, ParseOptionalBool);
        Merge(&merged.internal, prefix, "internal", get, ParseOptionalBool);
        Merge(&merged.facing, prefix, "facing", get, ParseFacing);
        Merge(&merged.order, prefix, "order", get, ParseOrder);
        Merge(&merged.rotation, prefix, "rotation", get, ParseRotation);
        Merge(&merged.prefer_rgb, prefix, "prefer_rgb", get, ParseOptionalBool);
        Merge(&merged.advertise_rgb, prefix, "advertise_rgb", get, ParseOptionalBool);
        Merge(&merged.flash_led, prefix, "flash_led", get, ParseLedNames);
        Merge(&merged.black_level, prefix, "black_level", get, ParseBlackLevel);
        Merge(&merged.tuning, prefix, "tuning", get, ParsePath);
    }
    return merged;
}

Properties::DeviceProperties Properties::LoadDeviceProperties(
        const std::vector<std::string>& selectors) {
    return LoadDeviceProperties(selectors, [](const std::string& name) {
        return ::android::base::GetProperty(name, "");
    });
}

std::string Properties::SanitizeSelector(const std::string& value) {
    std::string result = value;
    std::replace_if(
            result.begin(), result.end(),
            [](char c) {
                return !((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
                         (c >= 'A' && c <= 'Z') || c == ':' || c == '@' || c == '-');
            },
            '_');
    return result;
}

}  // namespace aidl::android::hardware::camera::mainline
