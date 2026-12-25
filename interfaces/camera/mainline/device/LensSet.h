/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <cstddef>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "device/CameraDescription.h"
#include "utils/Metadata.h"

namespace aidl::android::hardware::camera::mainline {

// A camera a logical multi-camera is made of.
struct Lens {
    // Its camera ID.
    std::string id;
    std::shared_ptr<const CameraDescription> description;
    // The zoom ratio of the logical camera that shows its whole field of view.
    float zoom = 1.0f;
    // Size of things in the middle of its image, relative to the main lens. For
    // a distorted wide lens that is more than `zoom`.
    float magnification = 1.0f;
};

// The lenses of a logical multi-camera: which one serves a zoom ratio, and what
// the settings of a request, which are in terms of the main camera, mean to it.
class LensSet {
  public:
    // The first of `lenses` is the main one, its field of view is that of zoom
    // ratio 1. Works out the zoom ratios and magnifications of the others. Null
    // with less than two different lenses.
    static std::shared_ptr<const LensSet> Create(std::vector<Lens> lenses);

    // From the widest to the narrowest one.
    const std::vector<Lens>& lenses() const { return lenses_; }
    const Lens& operator[](size_t index) const { return lenses_[index]; }
    // Index of the lens of a camera ID.
    std::optional<size_t> Find(const std::string& id) const;
    // Index of the main lens.
    size_t main() const { return main_; }
    float min_zoom() const { return lenses_.front().zoom; }
    float max_zoom() const;

    // The zoom ratio a request asks for, by zoom ratio or crop region.
    float Zoom(const Metadata& settings) const;
    // The narrowest lens that sees all of the field of view at `zoom`.
    size_t Choose(float zoom) const;
    // The lens to have ready while `active` is used: the one that takes over
    // next when the zoom ratio changes the least. `current` is kept as long as
    // the zoom ratio is about as far from both.
    size_t Standby(float zoom, size_t active, std::optional<size_t> current) const;

    // `settings` for a camera of its own behind that lens: fields of view as crop
    // regions, at zoom ratio 1. It sees all it can when that is not enough.
    // Towards the zoom ratio where a lens takes over, the field of view moves to
    // where that lens looks (see Align()).
    Metadata SettingsFor(const Metadata& settings, size_t lens) const;

    // Lenses do not look in exactly the same direction. What has been in the
    // image of lens `from` was found `x` and `y` (shares of the output's width
    // and height, at that zoom ratio) further in that of `to`: remembers the
    // direction of the one that is not the main lens.
    void Align(size_t from, size_t to, float zoom, double x, double y) const;

  private:
    // Where a lens looks, as a share of the main lens' field of view.
    struct Direction {
        double x = 0.0;
        double y = 0.0;
        bool known = false;
    };

    // How much of the lens' field of view the output leaves out at `zoom`, as
    // the zoom ratio of its own.
    double LocalZoom(double zoom, size_t lens) const;
    // Where the output looks at `zoom`.
    Direction ViewDirection(float zoom) const;

    explicit LensSet(std::vector<Lens> lenses)
        : lenses_(std::move(lenses)), directions_(lenses_.size()) {}

    std::vector<Lens> lenses_;
    size_t main_ = 0;
    mutable std::mutex lock_;
    // By lens.
    mutable std::vector<Direction> directions_;
};

}  // namespace aidl::android::hardware::camera::mainline
