/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#include "isp/FrameMerger.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <utility>

namespace aidl::android::hardware::camera::mainline {

namespace {

constexpr int kBandRows = 64;
// Tiles of the search, in pixels of the level.
constexpr int kSearchTile = 16;
// How far the motion of a tile may be from the one of the level below, and
// from none at the lowest.
constexpr int kFirstSearch = 4;
constexpr int kSearch = 2;
// Differences count in standard deviations of the noise of a mean of 3x3
// blocks: fully up to kSame, not at all from kOther on. The second term, a
// share of the level, allows for flicker.
constexpr double kSame = 1.5;
constexpr double kOther = 4.5;
constexpr double kLevelTolerance = 0.006;
constexpr int kCostShift = 10;

template <typename Task>
void ForBands(ThreadPool* pool, int rows, const Task& task) {
    pool->Run((rows + kBandRows - 1) / kBandRows, [&](int band) {
        const int first = band * kBandRows;
        task(first, std::min(first + kBandRows, rows));
    });
}

uint32_t Difference(const uint16_t* __restrict a, const uint16_t* __restrict b, int count) {
    uint32_t sum = 0;
    for (int x = 0; x < count; ++x) {
        const int difference = a[x] - b[x];
        sum += static_cast<uint32_t>(difference < 0 ? -difference : difference);
    }
    return sum;
}

}  // namespace

void FrameMerger::MakeGray(const RawImage& frame, std::array<Gray, kLevels>* levels) {
    for (int level = 0; level < kLevels; ++level) {
        Gray& gray = (*levels)[level];
        const int shift = level == 0 ? 0 : 2;
        const uint16_t* source = level == 0 ? frame.samples.data() : (*levels)[level - 1].data.data();
        const int stride = level == 0 ? size_.width : (*levels)[level - 1].width;
        gray.width = stride / 2;
        gray.height = (level == 0 ? size_.height : (*levels)[level - 1].height) / 2;
        gray.data.resize(static_cast<size_t>(gray.width) * gray.height);
        ForBands(pool_, gray.height, [&](int first, int last) {
            // Copies: the compiler vectorizes no loop with bounds that a store may change.
            const int width = gray.width;
            const int by = shift;
            for (int y = first; y < last; ++y) {
                const uint16_t* __restrict top = source + static_cast<size_t>(2 * y) * stride;
                const uint16_t* __restrict bottom = top + stride;
                uint16_t* __restrict row = gray.data.data() + static_cast<size_t>(y) * width;
                for (int x = 0; x < width; ++x) {
                    row[x] = static_cast<uint16_t>(
                            (top[2 * x] + top[2 * x + 1] + bottom[2 * x] + bottom[2 * x + 1]) >>
                            by);
                }
            }
        });
    }
}

void FrameMerger::Start(const RawImage& reference, int bits, int black, const NoiseModel& noise,
                        double gain) {
    size_ = reference.size;
    bits_ = bits;
    columns_ = (size_.width + kTile - 1) / kTile;
    rows_ = (size_.height + kTile - 1) / kTile;
    MakeGray(reference, &reference_);

    // Differences are sums over 3x3 blocks of 4 samples of both frames.
    const int white = (1 << bits) - 1;
    const double range = white - black;
    cost_.resize(4 * white + 1);
    for (size_t i = 0; i < cost_.size(); ++i) {
        const double level = std::max(i / 4.0 - black, 0.0) / range;
        const double variance =
                noise.shot * gain * level + noise.read * gain * gain + 1.0 / (12 * range * range);
        const double sigma = range * (std::sqrt(variance * 4 * 9 * 2) + kLevelTolerance * 36 * level);
        const double cost = kFullWeight / ((kOther - kSame) * sigma) * (1 << kCostShift);
        cost_[i] = static_cast<uint16_t>(std::clamp(std::lround(cost), 1L, 65535L));
    }

    sums_.resize(reference.samples.size());
    weights_.assign(static_cast<size_t>(size_.width / 2) * (size_.height / 2), kFullWeight);
    ForBands(pool_, size_.height, [&](int first, int last) {
        const size_t begin = static_cast<size_t>(first) * size_.width;
        const size_t end = static_cast<size_t>(last) * size_.width;
        const uint16_t* __restrict in = reference.samples.data();
        uint16_t* __restrict out = sums_.data();
        for (size_t i = begin; i < end; ++i) out[i] = static_cast<uint16_t>(in[i] * kFullWeight);
    });
}

void FrameMerger::Align() {
    std::vector<Motion> coarse;
    int coarse_columns = 0;
    int coarse_rows = 0;
    // The size of the last level's tiles is that of the merge.
    static_assert(kTile == 2 * kSearchTile * 2);
    for (int level = kLevels - 1; level >= 0; --level) {
        const Gray& a = reference_[level];
        const Gray& b = other_[level];
        const int tile = level == 0 ? kTile / 2 : kSearchTile;
        const int columns = (a.width + tile - 1) / tile;
        const int rows = (a.height + tile - 1) / tile;
        // Tiles cover the same as those of the level below, or a quarter.
        const int ratio = level == 0 ? 1 : 2;
        std::vector<Motion> motions(static_cast<size_t>(columns) * rows);
        const bool first = coarse.empty();
        pool_->Run(rows, [&](int row) {
            for (int column = 0; column < columns; ++column) {
                const int x0 = column * tile;
                const int y0 = row * tile;
                const int width = std::min(tile, a.width - x0);
                const int height = std::min(tile, a.height - y0);
                const auto cost = [&](Motion motion, uint32_t best) {
                    if (x0 + motion.x < 0 || y0 + motion.y < 0 ||
                        x0 + motion.x + width > b.width || y0 + motion.y + height > b.height) {
                        return std::numeric_limits<uint32_t>::max();
                    }
                    uint32_t sum = 0;
                    for (int y = 0; y < height && sum < best; y += level == 0 ? 2 : 1) {
                        sum += Difference(a.Row(y0 + y) + x0,
                                          b.Row(y0 + y + motion.y) + x0 + motion.x, width);
                    }
                    return sum;
                };
                Motion best;
                uint32_t lowest = std::numeric_limits<uint32_t>::max();
                const auto attempt = [&](Motion motion) {
                    const uint32_t value = cost(motion, lowest);
                    if (value < lowest) {
                        lowest = value;
                        best = motion;
                    }
                };
                attempt({0, 0});
                int range = kFirstSearch;
                if (!first) {
                    // The motions of the tile and its neighbours below.
                    const int cx = std::min(column / ratio, coarse_columns - 1);
                    const int cy = std::min(row / ratio, coarse_rows - 1);
                    constexpr int kNear[][2] = {{0, 0}, {-1, 0}, {1, 0}, {0, -1}, {0, 1}};
                    for (const auto& near : kNear) {
                        const int nx = std::clamp(cx + near[0], 0, coarse_columns - 1);
                        const int ny = std::clamp(cy + near[1], 0, coarse_rows - 1);
                        const Motion motion =
                                coarse[static_cast<size_t>(ny) * coarse_columns + nx];
                        attempt({static_cast<int16_t>(motion.x * 2),
                                 static_cast<int16_t>(motion.y * 2)});
                    }
                    range = level == 0 ? 1 : kSearch;
                }
                const Motion center = best;
                for (int dy = -range; dy <= range; ++dy) {
                    for (int dx = -range; dx <= range; ++dx) {
                        if (dx == 0 && dy == 0) continue;
                        attempt({static_cast<int16_t>(center.x + dx),
                                 static_cast<int16_t>(center.y + dy)});
                    }
                }
                motions[static_cast<size_t>(row) * columns + column] = best;
            }
        });
        coarse = std::move(motions);
        coarse_columns = columns;
        coarse_rows = rows;
    }
    motion_ = std::move(coarse);
}

void FrameMerger::MergeTile(const RawImage& frame, int column, int row) {
    constexpr int kBlocks = kTile / 2;
    const Gray& a = reference_[0];
    const Gray& b = other_[0];
    const Motion motion = motion_[static_cast<size_t>(row) * columns_ + column];
    // The blocks of the tile that are in the frame, with their neighbours.
    const int x0 = std::max({column * kBlocks, 1, 1 - motion.x});
    const int x1 = std::min({(column + 1) * kBlocks, a.width - 1, a.width - 1 - motion.x});
    const int y0 = std::max({row * kBlocks, 1, 1 - motion.y});
    const int y1 = std::min({(row + 1) * kBlocks, a.height - 1, a.height - 1 - motion.y});
    if (x0 >= x1 || y0 >= y1) return;
    const int width = x1 - x0;

    int32_t rows[3][kBlocks];
    const auto difference = [&](int y, int32_t* __restrict out) {
        const uint16_t* __restrict one = a.Row(y) + x0;
        const uint16_t* __restrict two = b.Row(y + motion.y) + x0 + motion.x;
        for (int x = 0; x < width; ++x) {
            out[x] = (two[x - 1] + two[x] + two[x + 1]) - (one[x - 1] + one[x] + one[x + 1]);
        }
    };
    difference(y0 - 1, rows[(y0 - 1) % 3]);
    difference(y0, rows[y0 % 3]);
    const uint16_t* const cost = cost_.data();
    constexpr uint32_t kFree = static_cast<uint32_t>((kSame / (kOther - kSame) + 1.0) * kFullWeight *
                                           (1 << kCostShift));
    for (int y = y0; y < y1; ++y) {
        difference(y + 1, rows[(y + 1) % 3]);
        uint16_t weight[kBlocks];
        const uint16_t* __restrict level = a.Row(y) + x0;
        uint8_t* __restrict totals = weights_.data() + static_cast<size_t>(y) * a.width + x0;
        for (int x = 0; x < width; ++x) {
            // At most 36 samples of 10 bits, so this fits.
            const uint32_t lost = static_cast<uint32_t>(std::abs(rows[0][x] + rows[1][x] +
                                                                 rows[2][x])) *
                                  cost[level[x]];
            weight[x] = static_cast<uint16_t>(std::min<uint32_t>(
                    (kFree - std::min(lost, kFree)) >> kCostShift, kFullWeight));
            totals[x] = static_cast<uint8_t>(totals[x] + weight[x]);
        }
        for (int i = 0; i < 2; ++i) {
            const uint16_t* __restrict in = frame.samples.data() +
                    static_cast<size_t>(2 * (y + motion.y) + i) * size_.width + 2 * (x0 + motion.x);
            uint16_t* __restrict out =
                    sums_.data() + static_cast<size_t>(2 * y + i) * size_.width + 2 * x0;
            for (int x = 0; x < width; ++x) {
                out[2 * x] = static_cast<uint16_t>(out[2 * x] + in[2 * x] * weight[x]);
                out[2 * x + 1] = static_cast<uint16_t>(out[2 * x + 1] + in[2 * x + 1] * weight[x]);
            }
        }
    }
}

void FrameMerger::Add(const RawImage& frame) {
    if (!(frame.size == size_)) return;
    MakeGray(frame, &other_);
    Align();
    pool_->Run(rows_, [&](int row) {
        for (int column = 0; column < columns_; ++column) MergeTile(frame, column, row);
    });
}

void FrameMerger::Finish(RawImage* frame) {
    frame->size = size_;
    frame->samples.resize(sums_.size());
    std::array<uint32_t, kMaxFrames * kFullWeight + 1> share{};
    for (size_t i = 1; i < share.size(); ++i) {
        share[i] = static_cast<uint32_t>(
                std::lround(static_cast<double>(1 << (16 + kBits - bits_)) / i));
    }
    counts_.assign(static_cast<size_t>(columns_) * rows_, 1.0f);
    const int blocks = size_.width / 2;
    pool_->Run(rows_, [&, blocks](int row) {
        std::vector<uint32_t> totals(columns_, 0);
        const int y1 = std::min((row + 1) * kTile, size_.height) / 2;
        for (int y = row * kTile / 2; y < y1; ++y) {
            const uint8_t* __restrict weight = weights_.data() + static_cast<size_t>(y) * blocks;
            const size_t offset = static_cast<size_t>(2 * y) * size_.width;
            for (int i = 0; i < 2; ++i) {
                const uint16_t* __restrict in = sums_.data() + offset + i * size_.width;
                uint16_t* __restrict out = frame->samples.data() + offset + i * size_.width;
                for (int x = 0; x < blocks; ++x) {
                    const uint32_t factor = share[weight[x]];
                    out[2 * x] = static_cast<uint16_t>((in[2 * x] * factor + (1u << 15)) >> 16);
                    out[2 * x + 1] =
                            static_cast<uint16_t>((in[2 * x + 1] * factor + (1u << 15)) >> 16);
                }
            }
            for (int x = 0; x < blocks; ++x) totals[2 * x / kTile] += weight[x];
        }
        const int height = y1 - row * kTile / 2;
        for (int column = 0; column < columns_; ++column) {
            const int width = std::min((column + 1) * kTile, size_.width) / 2 - column * kTile / 2;
            if (width <= 0 || height <= 0) continue;
            counts_[static_cast<size_t>(row) * columns_ + column] =
                    totals[column] / static_cast<float>(width * height * kFullWeight);
        }
    });
}

}  // namespace aidl::android::hardware::camera::mainline
