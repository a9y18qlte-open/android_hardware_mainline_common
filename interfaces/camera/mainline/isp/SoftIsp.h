/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

#include "convert/Image.h"
#include "isp/BayerFormat.h"
#include "isp/FrameMerger.h"
#include "isp/IspTuning.h"
#include "isp/ThreadPool.h"
#include "v4l2/VideoDevice.h"

namespace aidl::android::hardware::camera::mainline {

// Mean linear values of a region of a raw frame (0-1, black level removed,
// lens shading corrected, before any other gain) per colour, and the
// fraction of clipped samples.
struct IspZone {
    double red = 0.0;
    double green = 0.0;
    double blue = 0.0;
    double saturated = 0.0;
};

// Statistics of a raw frame, gathered on a grid of 2x2 blocks: the whole
// frame, and kZoneColumns x kZoneRows zones of it (row major).
struct IspStats {
    static constexpr int kZoneColumns = 16;
    static constexpr int kZoneRows = 12;

    bool valid = false;
    double red = 0.0;
    double green = 0.0;
    double blue = 0.0;
    double saturated = 0.0;
    std::vector<IspZone> zones;
};

// Mean samples of a raw 10 bit frame and of their two low bits (red, green,
// blue), on a coarse grid (row major).
struct LowBitStats {
    // Width of a column, in samples.
    static constexpr int kColumnWidth = 64;

    int columns = 0;
    int rows = 0;
    // Distance of the rows, in samples.
    int row_height = 0;
    std::vector<std::array<float, 3>> sample;
    std::vector<std::array<float, 3>> low_bits;
};

// The tone curve: linear light to output level (both 0-1), sRGB with more
// contrast for `contrast` above 0.
double ToneCurve(double linear, double contrast);

// `lsc` for frames that show only that part of the field of view.
LensShading CropShading(const LensShading& lsc, const FieldOfView& field);

// Gains on the grid of `lsc`, per BayerColor, that correct the colour shading
// fully and `luma_share` of the luminance shading.
std::array<std::vector<double>, 4> ShadingGains(const LensShading& lsc, double luma_share);

// How an app wants images to look, where that differs from the tuning.
struct IspLook {
    enum class HotPixelMode : uint8_t {
        kOff,
        kFast,
        kHighQuality,
    };

    // Largest coefficient of `ccm`.
    static constexpr float kMaxCcm = 4.0f;

    // Replaces the tuning's matrix (row major).
    std::optional<std::array<float, 9>> ccm;
    // Tone curves of red, green and blue as (in, out) pairs from 0 to 1, by
    // increasing input. Empty: the one of the tuning.
    std::array<std::vector<float>, 3> curves;
    bool shading = true;
    bool denoise = true;
    bool sharpen = true;
    HotPixelMode hot_pixel = HotPixelMode::kOff;
    // Multipliers for white balance gains (red, blue) and saturation, and
    // contrast offset added to the tuning curve.
    std::array<float, 2> wb_scale = {1.0f, 1.0f};
    float saturation_scale = 1.0f;
    float contrast_delta = 0.0f;

    bool operator==(const IspLook&) const = default;
};

// ToneCurve(), or `curve` (see IspLook) unless that is empty.
double ToneCurve(double linear, double contrast, const std::vector<float>& curve);
// The same for a scene that needs that shadow lift (see ToneMap.h). `curve`
// stays as it is.
double ToneCurve(double linear, double contrast, const std::vector<float>& curve, double lift);

// Points (see IspLook) of a curve, closer to each other in the shadows.
std::vector<float> SampleToneCurve(const std::function<double(double)>& curve);

// What 3A and the app tell the ISP to apply.
struct IspParams {
    double red_gain = 1.0;
    double blue_gain = 1.0;
    double digital_gain = 1.0;
    // Of the sensor, for the noise level.
    double analogue_gain = 1.0;
    IspLook look;
    // See ToneMap.h. Process() and the hardware ISP only do CurveLift() of it.
    double shadow_lift = 1.0;

    bool operator==(const IspParams&) const = default;
};

// An ISP on the CPU for sensors that only deliver raw Bayer data, spread over
// all cores:
//   1. black level, lens shading, white balance and digital gain, to 14 bit
//      linear samples;
//   2. demosaicing (Malvar-He-Cutler), or below full resolution one RGB
//      pixel per 2x2 block;
//   3. colour correction matrix and tone curve (sRGB gamma, optional
//      contrast);
//   4. RGB to I420 (BT.601), saturation, luma denoise and sharpening,
//      chroma denoise.
// ProcessStill() takes more time for a better image.
// Lens shading, the matrix, sharpening and denoising come from the IspTuning.
class SoftIsp {
  public:
    // Saturation applied to the chroma planes when the tuning has neither a
    // colour correction matrix nor a saturation of its own.
    static constexpr double kSaturation = 1.25;

    explicit SoftIsp(IspTuning tuning = {});
    explicit SoftIsp(std::optional<int> black_level);
    ~SoftIsp();

    // Size of the output relative to the frame, from 1/2 to 1.
    struct Scale {
        uint32_t numerator = 1;
        uint32_t denominator = 1;
        bool operator==(const Scale&) const = default;
    };
    static constexpr Scale kHalf = {1, 2};
    static constexpr Scale kFull = {1, 1};
    static uint32_t Scaled(uint32_t size, Scale scale) {
        return size * scale.numerator / scale.denominator;
    }

    // Below 1, every output pixel comes from the 2x2 Bayer block nearest to
    // it instead of being demosaiced: much faster, for outputs no larger
    // than that.
    void SetScale(Scale scale) { scale_ = scale; }
    Scale scale() const { return scale_; }

    // What part of the full field of view the next frames show: the lens
    // shading of the tuning is that of all of it.
    void SetField(const FieldOfView& field);

    // Processes one frame of `format` (a Bayer format, see IsIspPixelFormat())
    // into `out`, and gathers its statistics. When `roi` is given, demosaics
    // that sensor window at full resolution while keeping full-frame
    // statistics. False if the frame is unusable.
    bool Process(const CaptureFormat& format, const CapturedFrame& frame, const IspParams& params,
                 I420Image* out, std::optional<Rect> roi = std::nullopt);

    // Only gathers the statistics Process() would, for frames another ISP turns
    // into images. `low_bits` is left empty for frames that do not have 10 bits.
    bool Analyze(const CaptureFormat& format, const CapturedFrame& frame, const IspParams& params,
                 LowBitStats* low_bits = nullptr);

    // Copies the samples of a frame into `out`, one per 16 bit word. False if
    // the frame is unusable.
    bool Unpack(const CaptureFormat& format, const CapturedFrame& frame, RawImage* out);

    // Processes a raw frame, e.g. from Unpack(), as well as possible, for still
    // captures: shadows are lifted area by area instead of by the tone curve,
    // and noise is reduced at several scales by the noise model of the tuning.
    // `format` is that of the frames `raw` is from. Does not gather statistics.
    bool ProcessStill(const CaptureFormat& format, const RawImage& raw, const IspParams& params,
                      I420Image* out, std::optional<Rect> roi = std::nullopt);
    // The same for the average of several frames.
    bool ProcessStill(const CaptureFormat& format, const RawImage& average,
                      const FrameMerger& merger, const IspParams& params, I420Image* out,
                      std::optional<Rect> roi = std::nullopt);

    // Frees the memory ProcessStill() needs.
    void FinishStills() { still_.reset(); }

    // Starts to average frames of `format` with `reference`, that the sensor
    // took with that gain. Null when that is not possible.
    std::unique_ptr<FrameMerger> StartMerger(const CaptureFormat& format,
                                             const RawImage& reference, double analogue_gain);

    // FocusMeasure() of `window` (in pixels of the output) of the image
    // Process() would make, estimated from the frame's samples without
    // processing it. Nullopt at full resolution or when the frame is
    // unusable.
    std::optional<double> FocusMeasure(const CaptureFormat& format, const CapturedFrame& frame,
                                       const IspParams& params, const Rect& window);

    const IspStats& stats() const { return stats_; }
    // With the lens shading of the current field of view.
    const IspTuning& tuning() const { return tuning_; }

  private:
    struct Band;
    struct Still;
    struct Layout {
        BayerFormat bayer;
        uint32_t width;
        uint32_t height;
        uint32_t stride;
    };

    static std::optional<Layout> GetLayout(const CaptureFormat& format,
                                           const CapturedFrame& frame);

    void Prepare(const BayerFormat& bayer, uint32_t width, uint32_t height,
                 const IspParams& params);
    void BuildShading(uint32_t width, bool enabled);
    void BuildColor(const IspLook& look);
    void RowGains(int y, int color_even, int color_odd, uint32_t* gains) const;
    void UnpackRow(const BayerFormat& bayer, const uint8_t* data, uint32_t stride, int y,
                   Band* band, uint16_t* dst, bool stats, int roi_x = 0, int roi_width = -1);
    void AccumulateRowStats(const BayerFormat& bayer, int y, Band* band);
    void CollectStatsRow(const BayerFormat& bayer, const uint8_t* data, uint32_t stride, int y,
                         Band* band);
    void FinishStats(int bands);
    void ProcessBand(const BayerFormat& bayer, const uint8_t* data, uint32_t stride,
                     const Rect& roi, int y0, int y1, I420Image* out, Band* band);
    void ProcessBandHalf(const BayerFormat& bayer, const uint8_t* data, uint32_t stride, int y0,
                         int y1, I420Image* out, Band* band);
    void ProcessBandScaled(const BayerFormat& bayer, const uint8_t* data, uint32_t stride,
                           int y0, int y1, I420Image* out, Band* band);
    void EmitRows(Band* band, int rows, int y_first, int y0, int y1, int width, I420Image* out);
    void DenoiseChroma(I420Image* out);
    ThreadPool* Pool();
    bool ProcessStill(const BayerFormat& bayer, const RawImage& raw, int bits,
                      const FrameMerger* merger, const IspParams& params, I420Image* out,
                      const std::optional<Rect>& roi);
    void MapStillTones(const BayerFormat& bayer, const RawImage& raw, float black, float scale,
                       double lift);
    void DevelopStillBand(const BayerFormat& bayer, const RawImage& raw, float black, float scale,
                          const FrameMerger* merger, const Rect& roi, int y0, int y1);
    void FinishStillBand(int y0, int y1, I420Image* out);

    IspTuning tuning_;
    const std::optional<LensShading> full_shading_;
    FieldOfView field_;
    std::unique_ptr<ThreadPool> pool_;
    Scale scale_;
    // Per BayerColor: the column of its sample in the 2x2 block of each
    // output column, below full resolution.
    std::array<std::vector<int32_t>, 4> block_columns_;
    // Threshold of the luma denoise for the current frame (0 = off).
    int denoise_ = 0;
    // Threshold (14 bit linear) of hot pixel rejection for the current frame (0 = off).
    int hot_pixel_threshold_ = 0;
    bool hot_pixel_hq_ = false;
    IspStats stats_;

    int bits_ = 0;
    int black_ = 0;
    int clipped_ = 0;
    uint32_t width_ = 0;
    uint32_t height_ = 0;
    std::optional<IspParams> params_;
    // Per BayerColor, Q8: from (raw - black) to 14 bit linear, with white
    // balance and digital gain.
    std::array<uint32_t, 4> gain_{};
    std::array<double, 4> stats_scale_{};
    // Changes whenever gain_ or the shading does.
    uint64_t gains_generation_ = 1;
    std::vector<uint8_t> zone_column_;
    // Lens shading per BayerColor: the grid resampled to the frame's columns
    // (one row of the grid after another), Q12.
    std::array<std::vector<uint16_t>, 4> shading_;
    int32_t shading_rows_ = 0;
    std::array<int32_t, 9> ccm_{};
    bool identity_ccm_ = true;
    // The one of the tone curves.
    double curve_lift_ = 1.0;
    // Per output colour, the same one when their curves are.
    std::array<std::vector<uint8_t>, 3> tone_;
    std::array<const uint8_t*, 3> tones_{};
    std::array<uint8_t, 256> chroma_{};
    std::vector<std::unique_ptr<Band>> bands_;
    std::vector<uint8_t> scratch_;
    // Buffers of ProcessStill().
    std::shared_ptr<Still> still_;
};

// Demosaics an 8 bit Bayer mosaic of even width and height (at least 2x2)
// into libyuv ARGB. Exposed for the unit tests.
void DemosaicBilinear(const uint8_t* mosaic, int width, int height, const BayerFormat& format,
                      uint8_t* argb);

// Threshold (14 bit linear) for same-colour Bayer hot pixel rejection (0 = off).
int HotPixelThreshold(IspLook::HotPixelMode mode, double gain, const NoiseModel& noise);

// Rejects isolated hot/cold single-pixel outliers in a row of 14 bit linear
// Bayer samples using the 8 same-colour neighbours at (+/-2, +/-2), (+/-2, 0),
// (0, +/-2). Caller must provide at least 2 margin samples on all four sides.
void CorrectHotPixelsRow(int16_t* row, int stride, int width, int threshold, bool high_quality);
void CorrectHotPixelsRow(uint16_t* row, int stride, int width, int threshold, bool high_quality);

}  // namespace aidl::android::hardware::camera::mainline
