/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#include "device/LensSet.h"

#include <algorithm>
#include <array>
#include <cmath>

#include <system/camera_metadata.h>

namespace aidl::android::hardware::camera::mainline {

namespace {

// Zoom ratios this close (relative to each other) are the same.
constexpr float kZoomEpsilon = 1e-3f;
// How much nearer (as a factor of the zoom ratio) another lens has to be to
// replace the one on standby.
constexpr double kStandbyHysteresis = 1.1;

// Tangent of half the horizontal field of view, 0 if unknown.
double HalfWidth(const CameraDescription& description) {
    const auto size = description.characteristics().GetFloats(ANDROID_SENSOR_INFO_PHYSICAL_SIZE);
    if (size.size() != 2 || description.focal_length() <= 0.0f) return 0.0;
    return size[0] / (2.0 * description.focal_length());
}

// What the output shows, as shares of the main lens' field of view.
struct View {
    double x, y, width, height;
    // By zoom ratio rather than crop region.
    bool zoomed;
};

View ParseView(const Metadata& settings, Size array) {
    const float zoom = settings.GetFloat(ANDROID_CONTROL_ZOOM_RATIO).value_or(1.0f);
    if (zoom > 0.0f && std::abs(zoom - 1.0f) > kZoomEpsilon) {
        return {0.5, 0.5, 1.0 / zoom, 1.0 / zoom, true};
    }
    const auto crop = settings.GetI32s(ANDROID_SCALER_CROP_REGION);
    if (crop.size() != 4 || crop[2] <= 0 || crop[3] <= 0) return {0.5, 0.5, 1.0, 1.0, false};
    const double width = array.width;
    const double height = array.height;
    return {(crop[0] + crop[2] / 2.0) / width, (crop[1] + crop[3] / 2.0) / height,
            crop[2] / width, crop[3] / height, false};
}

}  // namespace

std::shared_ptr<const LensSet> LensSet::Create(std::vector<Lens> lenses) {
    if (lenses.empty()) return nullptr;
    const std::string main = lenses.front().id;
    const double main_width = HalfWidth(*lenses.front().description);
    if (main_width <= 0.0) return nullptr;
    for (auto& lens : lenses) {
        const double width = HalfWidth(*lens.description);
        if (width <= 0.0) return nullptr;
        lens.zoom = static_cast<float>(main_width / width);
        lens.magnification = lens.description->magnification().value_or(lens.zoom);
        // Where a narrow lens takes over, things have to keep their size.
        if (lens.zoom > 1.0f) lens.zoom = lens.magnification;
        if (lens.id == main) lens.magnification = 1.0f;
    }
    std::sort(lenses.begin(), lenses.end(),
              [](const Lens& a, const Lens& b) { return a.zoom < b.zoom; });
    for (size_t i = 0; i + 1 < lenses.size(); ++i) {
        if (lenses[i + 1].zoom < lenses[i].zoom * 1.1f) return nullptr;
    }
    if (lenses.size() < 2) return nullptr;
    std::shared_ptr<LensSet> set(new LensSet(std::move(lenses)));
    while (set->lenses_[set->main_].id != main) ++set->main_;
    return set;
}

std::optional<size_t> LensSet::Find(const std::string& id) const {
    for (size_t i = 0; i < lenses_.size(); ++i) {
        if (lenses_[i].id == id) return i;
    }
    return std::nullopt;
}

float LensSet::max_zoom() const {
    return lenses_.back().zoom * lenses_.back().description->max_zoom();
}

float LensSet::Zoom(const Metadata& settings) const {
    const View view = ParseView(settings, lenses_[main_].description->active_array());
    const double size = std::max({view.width, view.height, 1e-3});
    return std::clamp(static_cast<float>(1.0 / size), min_zoom(), max_zoom());
}

size_t LensSet::Choose(float zoom) const {
    size_t chosen = 0;
    for (size_t i = 1; i < lenses_.size(); ++i) {
        if (lenses_[i].zoom <= zoom * (1.0f + kZoomEpsilon)) chosen = i;
    }
    return chosen;
}

size_t LensSet::Standby(float zoom, size_t active, std::optional<size_t> current) const {
    const size_t wanted = Choose(zoom);
    if (wanted != active) return wanted;
    if (active == 0) return 1;
    if (active + 1 == lenses_.size()) return active - 1;
    // The wider one takes over below lenses_[active].zoom, the narrower one at its own.
    double wider = std::max(zoom / lenses_[active].zoom, 1.0f);
    double narrower = std::max(lenses_[active + 1].zoom / zoom, 1.0f);
    if (current == active - 1) narrower *= kStandbyHysteresis;
    if (current == active + 1) wider *= kStandbyHysteresis;
    return wider <= narrower ? active - 1 : active + 1;
}

double LensSet::LocalZoom(double zoom, size_t lens) const {
    const Lens& l = lenses_[lens];
    if (lens >= main_) return zoom / l.zoom;
    // Shows everything at its zoom ratio and things in the same size as the main
    // lens at 1. With distortion that is not in proportion.
    const double exponent = std::log(l.magnification) / std::log(l.zoom);
    return std::pow(zoom / l.zoom, exponent);
}

LensSet::Direction LensSet::ViewDirection(float zoom) const {
    std::lock_guard<std::mutex> lock(lock_);
    if (zoom <= lenses_.front().zoom) return directions_.front();
    for (size_t i = 1; i < lenses_.size(); ++i) {
        if (zoom > lenses_[i].zoom) continue;
        const double share = std::log(zoom / lenses_[i - 1].zoom) /
                             std::log(lenses_[i].zoom / lenses_[i - 1].zoom);
        const Direction& a = directions_[i - 1];
        const Direction& b = directions_[i];
        return {a.x + (b.x - a.x) * share, a.y + (b.y - a.y) * share, true};
    }
    return directions_.back();
}

void LensSet::Align(size_t from, size_t to, float zoom, double x, double y) const {
    if (from == to || (from != main_ && to != main_)) return;
    const size_t lens = from == main_ ? to : from;
    const double sign = from == main_ ? -1.0 : 1.0;
    std::lock_guard<std::mutex> lock(lock_);
    Direction& direction = directions_[lens];
    // It depends on the distance as well.
    const double weight = direction.known ? 0.5 : 1.0;
    direction.x += sign * weight * x / zoom;
    direction.y += sign * weight * y / zoom;
    direction.known = true;
}

Metadata LensSet::SettingsFor(const Metadata& settings, size_t lens) const {
    const Size main = lenses_[main_].description->active_array();
    const Size array = lenses_[lens].description->active_array();
    const View view = ParseView(settings, main);
    const double zoom = 1.0 / std::max({view.width, view.height, 1e-3});
    const double local = LocalZoom(zoom, lens);
    Direction look;
    {
        std::lock_guard<std::mutex> lock(lock_);
        look = directions_[lens];
    }
    const Direction wanted = view.zoomed ? ViewDirection(static_cast<float>(zoom)) : Direction();

    // The part of its field of view, as shares.
    const double magnification = lenses_[lens].magnification;
    const double width = std::min(view.width * zoom / local, 1.0);
    const double height = std::min(view.height * zoom / local, 1.0);
    const double left =
            std::clamp(0.5 + (view.x - 0.5 + wanted.x - look.x) * magnification - width / 2.0, 0.0,
                       1.0 - width);
    const double top =
            std::clamp(0.5 + (view.y - 0.5 + wanted.y - look.y) * magnification - height / 2.0,
                       0.0, 1.0 - height);
    const auto pixels = [](double share, int32_t size) {
        return std::clamp(static_cast<int32_t>(std::lround(share * size)), 0, size);
    };

    Metadata result = settings;
    result.SetFloat(ANDROID_CONTROL_ZOOM_RATIO, 1.0f);
    result.Set(ANDROID_SCALER_CROP_REGION,
               std::vector<int32_t>{pixels(left, array.width), pixels(top, array.height),
                                    pixels(width, array.width), pixels(height, array.height)});
    for (const uint32_t tag : {ANDROID_CONTROL_AE_REGIONS, ANDROID_CONTROL_AF_REGIONS}) {
        std::vector<int32_t> regions = settings.GetI32s(tag);
        if (regions.empty()) continue;
        for (size_t i = 0; i + 5 <= regions.size(); i += 5) {
            for (size_t k = 0; k < 4; ++k) {
                const bool x = k % 2 == 0;
                double share =
                        static_cast<double>(regions[i + k]) / (x ? main.width : main.height);
                // With a zoom ratio they are relative to what the output shows,
                // otherwise to the array.
                if (!view.zoomed) {
                    share = x ? (share - view.x) / view.width + 0.5
                              : (share - view.y) / view.height + 0.5;
                }
                regions[i + k] = x ? pixels(left + share * width, array.width)
                                   : pixels(top + share * height, array.height);
            }
        }
        result.Set(tag, regions);
    }
    return result;
}

}  // namespace aidl::android::hardware::camera::mainline
