/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <array>
#include <cstdint>
#include <vector>

#include "convert/Image.h"
#include "isp/IspTuning.h"
#include "isp/ThreadPool.h"

namespace aidl::android::hardware::camera::mainline {

// Averages raw Bayer frames of one exposure, which lowers their noise. Every
// frame is aligned with the first one in tiles, by whole 2x2 Bayer blocks, and
// counts only where it shows the same, i.e. where it differs by no more than
// noise does.
class FrameMerger {
  public:
    // Bits of the samples of the result, whatever those of the frames.
    static constexpr int kBits = 14;
    static constexpr int kMaxFrames = 8;
    // Largest frames it takes have this many bits per sample.
    static constexpr int kMaxInputBits = 10;

    explicit FrameMerger(ThreadPool* pool) : pool_(pool) {}

    // Starts with the frame the others are aligned with. `noise` is that of
    // its samples at `gain`.
    void Start(const RawImage& reference, int bits, int black, const NoiseModel& noise,
               double gain);
    // Frames of the same size and exposure; no more than kMaxFrames - 1.
    void Add(const RawImage& frame);
    // Replaces `frame`, which may be the reference, by the average, with kBits
    // bits per sample.
    void Finish(RawImage* frame);

    // Side of the cells of frame_counts(), in samples.
    static constexpr int kTile = 64;
    // After Finish(): how many frames the samples of each kTile x kTile cell
    // are the average of (row major), as far as noise is concerned.
    const std::vector<float>& frame_counts() const { return counts_; }
    int columns() const { return columns_; }
    int rows() const { return rows_; }

  private:
    // Half the size of the frame, and of each other.
    static constexpr int kLevels = 4;
    // Weight of a frame that shows the same.
    static constexpr int kFullWeight = 8;

    struct Gray {
        int width = 0;
        int height = 0;
        UninitializedVector<uint16_t> data;
        const uint16_t* Row(int y) const { return data.data() + static_cast<size_t>(y) * width; }
    };
    struct Motion {
        int16_t x = 0;
        int16_t y = 0;
    };

    void MakeGray(const RawImage& frame, std::array<Gray, kLevels>* levels);
    void Align();
    void MergeTile(const RawImage& frame, int column, int row);

    ThreadPool* const pool_;
    Size size_;
    int bits_ = 0;
    int columns_ = 0;
    int rows_ = 0;
    std::array<Gray, kLevels> reference_;
    std::array<Gray, kLevels> other_;
    std::vector<Motion> motion_;
    // By the sum of a block's samples: the weight a unit of difference costs.
    std::vector<uint16_t> cost_;
    UninitializedVector<uint16_t> sums_;
    // Per 2x2 block.
    std::vector<uint8_t> weights_;
    std::vector<float> counts_;
};

}  // namespace aidl::android::hardware::camera::mainline
