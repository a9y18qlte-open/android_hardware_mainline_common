/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <cstdint>
#include <memory>
#include <new>
#include <utility>
#include <vector>

#include "device/StreamPlanner.h"

namespace aidl::android::hardware::camera::mainline {

struct Rect {
    int32_t x = 0;
    int32_t y = 0;
    int32_t width = 0;
    int32_t height = 0;

    bool operator==(const Rect& other) const {
        return x == other.x && y == other.y && width == other.width && height == other.height;
    }
};

// A planar YUV 4:2:0 image in memory owned by this object. Reused from frame
// to frame; Resize() only reallocates when growing.
class I420Image {
  public:
    void Resize(int32_t width, int32_t height);

    int32_t width() const { return width_; }
    int32_t height() const { return height_; }
    Size size() const { return {width_, height_}; }

    uint8_t* y() { return data_.data(); }
    uint8_t* u() { return data_.data() + y_size(); }
    uint8_t* v() { return u() + uv_size(); }
    const uint8_t* y() const { return data_.data(); }
    const uint8_t* u() const { return data_.data() + y_size(); }
    const uint8_t* v() const { return u() + uv_size(); }
    int32_t y_stride() const { return width_; }
    int32_t uv_stride() const { return (width_ + 1) / 2; }

    // Full range (JPEG) rather than video range YCbCr.
    bool full_range = false;

  private:
    size_t y_size() const { return static_cast<size_t>(width_) * height_; }
    size_t uv_size() const { return static_cast<size_t>(uv_stride()) * ((height_ + 1) / 2); }

    int32_t width_ = 0;
    int32_t height_ = 0;
    std::vector<uint8_t> data_;
};

// For vectors of numbers that are written before they are read: resize() leaves
// new elements as they are, which takes no time and memory until then.
template <typename T>
struct UninitializedAllocator : std::allocator<T> {
    template <typename U>
    struct rebind {
        using other = UninitializedAllocator<U>;
    };
    UninitializedAllocator() = default;
    template <typename U>
    UninitializedAllocator(const UninitializedAllocator<U>&) {}

    template <typename U>
    void construct(U* element) {
        ::new (static_cast<void*>(element)) U;
    }
    template <typename U, typename... Args>
    void construct(U* element, Args&&... args) {
        ::new (static_cast<void*>(element)) U(std::forward<Args>(args)...);
    }
};
template <typename T>
using UninitializedVector = std::vector<T, UninitializedAllocator<T>>;

// The samples of a raw Bayer frame, without padding.
struct RawImage {
    Size size;
    UninitializedVector<uint16_t> samples;
};

// Where to write a YUV 4:2:0 output: planar or semi-planar (either chroma
// order), as described by an android_ycbcr of a locked graphic buffer.
struct YuvDestination {
    uint8_t* y = nullptr;
    uint8_t* cb = nullptr;
    uint8_t* cr = nullptr;
    int32_t y_stride = 0;
    int32_t c_stride = 0;
    // 1: planar, 2: interleaved.
    int32_t c_step = 1;
};

// A semi-planar YUV 4:2:0 image in a dma-buf, without tiling or compression.
struct DmaBufYuv {
    // Belongs to whoever described the buffer.
    int fd = -1;
    Size size;
    int32_t y_offset = 0;
    int32_t y_stride = 0;
    int32_t c_offset = 0;
    int32_t c_stride = 0;
    // NV21 rather than NV12.
    bool cr_first = false;
};

// Where to write an RGBA 8888 output (bytes R, G, B, A in memory).
struct RgbaDestination {
    uint8_t* data = nullptr;
    int32_t stride_bytes = 0;
};

}  // namespace aidl::android::hardware::camera::mainline
