/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <linux/media-bus-format.h>
#include <linux/videodev2.h>

#include <array>
#include <cstdint>
#include <deque>
#include <optional>
#include <utility>
#include <vector>

#include "convert/Image.h"
#include "isp/IspTuning.h"
#include "isp/SoftIsp.h"
#include "v4l2/Controls.h"

namespace aidl::android::hardware::camera::mainline {

// The ISP of a Qualcomm CAMSS VFE: turns the sensor's raw Bayer data into NV12
// on its way to a second video node. Set up through the controls of its
// sub-device (linux/qcom-camss-isp.h) with what the software ISP would do.
class HardwareIsp {
  public:
    static constexpr uint32_t kControlBase = V4L2_CID_USER_BASE + 0x1240;
    static constexpr uint32_t kBlackLevel = kControlBase + 0;
    static constexpr uint32_t kWhiteBalance = kControlBase + 1;
    static constexpr uint32_t kColorMatrix = kControlBase + 2;
    static constexpr uint32_t kGamma = kControlBase + 3;
    static constexpr uint32_t kLensShading = kControlBase + 4;

    static constexpr int kGammaPoints = 513;
    static constexpr int kShadingColumns = 17;
    static constexpr int kShadingRows = 13;

    // Media bus code of its source pad, and the pixel format of its video node.
    static constexpr uint32_t kOutputCode = MEDIA_BUS_FMT_YUYV8_1_5X8;
    static constexpr uint32_t kOutputFormat = V4L2_PIX_FMT_NV12;
    // Widest frame it takes.
    static constexpr int32_t kMaxWidth = 4096;

    // Whether a sub-device is such an ISP.
    static bool IsSupported(ControlDevice* device);
    // The closest size not above `size` that it can write.
    static Size OutputSize(Size size);
    HardwareIsp(ControlDevice* device, const IspTuning& tuning);

    // Whether it can make images that look like that: it has a single tone
    // curve.
    static bool Supports(const IspLook& look) {
        return look.curves[0] == look.curves[1] && look.curves[0] == look.curves[2];
    }

    // Sets everything, before streaming starts.
    bool Start(const IspParams& params);
    // Sets what changed, for one of the next frames.
    bool Apply(const IspParams& params);
    // What applied at that time (CLOCK_MONOTONIC), if it is known.
    const IspParams* ParamsAt(int64_t time_ns) const;
    // Corrects the colours of dark areas. The VFE only sees the upper 8 of the
    // sensor's 10 bits, which tints dark areas without enough noise. `stats`
    // are those of the raw frame `image` was made of.
    // Without `measured`, `stats` are those of the last call, whose correction
    // is used again.
    void CorrectShadows(const LowBitStats& stats, I420Image* image, bool measured = true);

  private:
    // Rows of chroma that share their correction.
    struct CorrectionBand {
        bool needed = false;
        // What to add to Cb and Cr, by column.
        std::vector<int16_t> offsets[2];
    };

    void UpdateCorrection(const LowBitStats& stats, const I420Image& image);

    ControlValue WhiteBalance(const IspParams& params) const;
    void AddGamma(const IspLook& look, std::vector<ControlValue>* controls);
    void AddLook(const IspLook& look, std::vector<ControlValue>* controls);
    void Applied(const IspParams& params);

    ControlDevice* const device_;
    const IspTuning& tuning_;
    // Shading gains below 1 are not possible: what the grid was scaled up by.
    double shading_scale_ = 1.0;
    std::optional<IspParams> params_;
    // The last ones, and when they were set.
    std::deque<std::pair<int64_t, IspParams>> history_;
    std::vector<int32_t> matrix_;
    std::vector<uint16_t> gamma_;
    double curve_lift_ = 1.0;
    double saturation_ = 1.0;
    std::array<std::vector<double>, 4> shading_;
    // Shading gains of the cells of the last statistics.
    std::vector<std::array<float, 3>> cell_shading_;
    std::vector<CorrectionBand> bands_;
    // By how much the low bits of each cell differ from what the driver assumes,
    // averaged over a few frames.
    std::vector<std::array<float, 3>> low_bits_;
};

}  // namespace aidl::android::hardware::camera::mainline
