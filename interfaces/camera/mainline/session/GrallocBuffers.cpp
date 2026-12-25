/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "MainlineCamera_Gralloc"

#include <unistd.h>

#include <aidl/android/hardware/graphics/common/BufferUsage.h>
#include <aidl/android/hardware/graphics/common/PlaneLayoutComponentType.h>
#include <android-base/logging.h>
#include <ui/GraphicBufferMapper.h>
#include <ui/Rect.h>

#include "session/GraphicBuffers.h"

namespace aidl::android::hardware::camera::mainline {

namespace {

using ::aidl::android::hardware::graphics::common::BufferUsage;
using ::aidl::android::hardware::graphics::common::PlaneLayoutComponentType;
using ::android::GraphicBufferMapper;

constexpr uint32_t kWriteUsage = static_cast<uint32_t>(BufferUsage::CPU_WRITE_OFTEN);

// A native_handle_t borrowing the file descriptors of `handle`; free it with
// native_handle_delete(), not native_handle_close().
native_handle_t* MakeFromAidl(const ::aidl::android::hardware::common::NativeHandle& handle) {
    native_handle_t* raw = native_handle_create(static_cast<int>(handle.fds.size()),
                                                static_cast<int>(handle.ints.size()));
    if (raw == nullptr) return nullptr;
    for (size_t i = 0; i < handle.fds.size(); ++i) raw->data[i] = handle.fds[i].get();
    for (size_t i = 0; i < handle.ints.size(); ++i) {
        raw->data[handle.fds.size() + i] = handle.ints[i];
    }
    return raw;
}

class GrallocBuffers : public GraphicBuffers {
  public:
    buffer_handle_t Import(const ::aidl::android::hardware::common::NativeHandle& handle) override {
        // Borrows the file descriptors of `handle`; importing clones them.
        native_handle_t* raw = MakeFromAidl(handle);
        if (raw == nullptr) return nullptr;
        buffer_handle_t imported = nullptr;
        const auto status = GraphicBufferMapper::get().importBufferNoValidate(raw, &imported);
        native_handle_delete(raw);
        if (status != ::android::OK) {
            LOG(ERROR) << "failed to import a buffer: " << status;
            return nullptr;
        }
        return imported;
    }

    void Free(buffer_handle_t buffer) override { GraphicBufferMapper::get().freeBuffer(buffer); }

    std::optional<YuvDestination> LockYuv(buffer_handle_t buffer, Size size) override {
        android_ycbcr ycbcr = {};
        const auto status = GraphicBufferMapper::get().lockYCbCr(
                buffer, kWriteUsage, ::android::Rect(size.width, size.height), &ycbcr);
        if (status != ::android::OK) {
            LOG(ERROR) << "failed to lock a YUV buffer: " << status;
            return std::nullopt;
        }
        return YuvDestination{
                .y = static_cast<uint8_t*>(ycbcr.y),
                .cb = static_cast<uint8_t*>(ycbcr.cb),
                .cr = static_cast<uint8_t*>(ycbcr.cr),
                .y_stride = static_cast<int32_t>(ycbcr.ystride),
                .c_stride = static_cast<int32_t>(ycbcr.cstride),
                .c_step = static_cast<int32_t>(ycbcr.chroma_step),
        };
    }

    std::optional<RgbaDestination> Lock(buffer_handle_t buffer, Size size) override {
        void* address = nullptr;
        const auto status = GraphicBufferMapper::get().lock(
                buffer, kWriteUsage, ::android::Rect(size.width, size.height), &address);
        if (status != ::android::OK || address == nullptr) {
            LOG(ERROR) << "failed to lock a buffer: " << status;
            return std::nullopt;
        }
        int32_t stride = size.width * 4;
        std::vector<::android::ui::PlaneLayout> layouts;
        if (GraphicBufferMapper::get().getPlaneLayouts(buffer, &layouts) == ::android::OK &&
            !layouts.empty() && layouts[0].strideInBytes > 0) {
            stride = static_cast<int32_t>(layouts[0].strideInBytes);
        }
        return RgbaDestination{.data = static_cast<uint8_t*>(address), .stride_bytes = stride};
    }

    void Unlock(buffer_handle_t buffer) override {
        if (GraphicBufferMapper::get().unlock(buffer) != ::android::OK) {
            LOG(WARNING) << "failed to unlock a buffer";
        }
    }

    std::optional<DmaBufYuv> Describe(buffer_handle_t buffer, Size size) override {
        uint64_t modifier = 0;
        std::vector<::android::ui::PlaneLayout> layouts;
        // DRM_FORMAT_MOD_LINEAR is 0.
        if (buffer->numFds < 1 ||
            GraphicBufferMapper::get().getPixelFormatModifier(buffer, &modifier) != ::android::OK ||
            modifier != 0 ||
            GraphicBufferMapper::get().getPlaneLayouts(buffer, &layouts) != ::android::OK) {
            return std::nullopt;
        }
        DmaBufYuv image = {.fd = buffer->data[0], .size = size};
        std::optional<int64_t> cb, cr;
        for (const auto& layout : layouts) {
            for (const auto& component : layout.components) {
                const int64_t offset = layout.offsetInBytes + component.offsetInBits / 8;
                switch (static_cast<PlaneLayoutComponentType>(component.type.value)) {
                    case PlaneLayoutComponentType::Y:
                        if (layout.sampleIncrementInBits != 8) return std::nullopt;
                        image.y_offset = static_cast<int32_t>(offset);
                        image.y_stride = static_cast<int32_t>(layout.strideInBytes);
                        break;
                    case PlaneLayoutComponentType::CB:
                    case PlaneLayoutComponentType::CR:
                        if (layout.sampleIncrementInBits != 16) return std::nullopt;
                        (component.type.value == static_cast<int64_t>(PlaneLayoutComponentType::CB)
                                 ? cb
                                 : cr) = offset;
                        image.c_stride = static_cast<int32_t>(layout.strideInBytes);
                        break;
                    default:
                        return std::nullopt;
                }
            }
        }
        if (!cb.has_value() || !cr.has_value() || std::abs(*cb - *cr) != 1 ||
            image.y_stride < size.width || image.c_stride < size.width) {
            return std::nullopt;
        }
        image.c_offset = static_cast<int32_t>(std::min(*cb, *cr));
        image.cr_first = *cr < *cb;
        const off64_t length = lseek64(image.fd, 0, SEEK_END);
        const int64_t end = image.c_offset + static_cast<int64_t>(image.c_stride) *
                                                     ((size.height + 1) / 2 - 1) + size.width;
        if (length < end) return std::nullopt;
        return image;
    }
};

}  // namespace

std::shared_ptr<GraphicBuffers> CreateGrallocBuffers() {
    return std::make_shared<GrallocBuffers>();
}

}  // namespace aidl::android::hardware::camera::mainline
