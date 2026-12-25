/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "convert/Image.h"
#include "device/StreamPlanner.h"
#include "isp/IspTuning.h"

namespace aidl::android::hardware::camera::mainline {

class CameraDescription;

// Wire protocol shared with the vendor bokeh helper executable.
constexpr uint32_t kBokehRequestMagic = 0x31484b42u;   // "BKH1"
constexpr uint32_t kBokehResponseMagic = 0x31524b42u;  // "BKR1"
constexpr uint32_t kBokehProtocolVersion = 1u;
constexpr uint32_t kBokehFlagNv12 = 1u << 0;

struct BokehRequestHeader {
    uint32_t magic;
    uint32_t version;
    uint32_t main_w;
    uint32_t main_h;
    uint32_t aux_w;
    uint32_t aux_h;
    uint32_t main_crop_w;
    uint32_t main_crop_h;
    uint32_t aux_crop_w;
    uint32_t aux_crop_h;
    uint32_t cal_size;
    int32_t focus_x;
    int32_t focus_y;
    int32_t blur;
    float fov;
    uint32_t flags;
};

struct BokehResponseHeader {
    uint32_t magic;
    int32_t status;
    uint32_t out_w;
    uint32_t out_h;
    uint32_t out_bytes;
};

// Resolved, ready-to-use bokeh configuration for one camera.
struct BokehInfo {
    std::string helper;
    std::shared_ptr<const CameraDescription> depth_description;
    std::vector<uint8_t> calibration;
    Size max_size;
    float fov = 72.0f;
};

// Applies vendor.camera.bokeh.{enable,helper,cal_path,cal_offset} overrides.
// Returns false if bokeh is explicitly disabled.
bool ApplyBokehOverrides(BokehConfig* config,
                         const std::function<std::string(const std::string&)>& get);
bool ApplyBokehOverrides(BokehConfig* config);

// Reads `size` bytes from `path` at `offset` and rejects blank (all 0x00 or
// all 0xFF) calibration blobs.
bool ReadBokehCalibration(const std::string& path, uint64_t offset, uint32_t size,
                          std::vector<uint8_t>* out);

// Largest binned (strictly smaller than active array) full-field capture mode
// suitable for bokeh stills, or the active array size when no such mode exists.
Size BokehMaxSize(const StreamPlanner& planner);

// Centered even-aligned crop of `src` matching the aspect ratio of `aspect`.
Rect BokehAspectCrop(Size src, Size aspect);

// Packs the even-aligned `crop` of `image` into tightly packed NV21 (Y + VU).
std::vector<uint8_t> PackI420ToNv21(const I420Image& image, const Rect& crop);

// Unpacks tightly packed NV21 into `out` (preserving `full_range`).
bool UnpackNv21ToI420(const uint8_t* nv21, size_t bytes, Size size, bool full_range,
                      I420Image* out);

// Runs `helper` over anonymous pipes with the binary protocol above.
bool RunBokehIpc(const std::string& helper, const std::vector<uint8_t>& cal,
                 const uint8_t* main_nv21, Size main_size, const uint8_t* aux_nv21, Size aux_size,
                 Size main_crop, Size aux_crop, int32_t focus_x, int32_t focus_y, int32_t blur,
                 float fov, uint32_t flags, std::vector<uint8_t>* out_nv21, int timeout_ms = 8000);

// Runs bokeh processing on `main_image` (cropped to `main_region` and scaled to
// `target_size`) using `aux_image` (cropped to match `target_size`'s aspect).
bool RunBokeh(const BokehInfo& info, const I420Image& main_image, const Rect& main_region,
              Size target_size, const I420Image& aux_image, Size main_active, Size aux_active,
              int32_t focus_x, int32_t focus_y, int32_t blur, I420Image* out,
              int timeout_ms = 8000);

// Configured blur intensity (0-100), from vendor.camera.bokeh.blur (default 70).
int32_t BokehBlurLevel();

}  // namespace aidl::android::hardware::camera::mainline