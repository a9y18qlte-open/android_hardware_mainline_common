/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <cstddef>
#include <cstdint>

namespace drmfb {

// Converts little-endian 32-bit RGB pixels. The loop has to stay simple enough
// for the compiler to vectorize.
inline void ConvertPixels(const uint32_t* source, uint32_t* destination, size_t count,
                          bool swap_red_blue, bool force_opaque) {
    const uint32_t alpha = force_opaque ? 0xff000000u : 0u;
    if (swap_red_blue) {
        for (size_t i = 0; i < count; ++i) {
            const uint32_t pixel = source[i];
            destination[i] = (pixel & 0xff00ff00u) | ((pixel & 0xffu) << 16) |
                             ((pixel >> 16) & 0xffu) | alpha;
        }
    } else {
        for (size_t i = 0; i < count; ++i) destination[i] = source[i] | alpha;
    }
}

}  // namespace drmfb
