/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <memory>

#include <android-base/unique_fd.h>

#include "convert/Image.h"
#include "stab/Stabilizer.h"

namespace aidl::android::hardware::camera::mainline {

// Draws bent images with the GPU, from and to memory that others can use as
// well. To be used by one thread only.
class GlWarper {
  public:
    // Returns nullptr when the GPU can not do that.
    static std::unique_ptr<GlWarper> Create();
    // Whether the GPU can warp and scale DMA-buf images on this device.
    static bool IsAvailable();
    // A plain grid covering `crop` within an image of `image` size.
    static WarpMesh CropMesh(Size image, const Rect& crop);
    virtual ~GlWarper() = default;

    // Sets the image to draw from, which is copied.
    virtual bool SetImage(const I420Image& image) = 0;
    // Draws what `mesh` tells into all of `target`. Finish() has to be called
    // after the last one of an image.
    virtual bool Draw(const WarpMesh& mesh, const DmaBufYuv& target) = 0;
    // The same into an image of `size`, which is complete on return.
    virtual bool Draw(const WarpMesh& mesh, Size size, I420Image* target) = 0;
    // Waits until everything is drawn, or if `fence` is given and the GPU can do
    // that, sets it to one that signals then.
    virtual bool Finish(::android::base::unique_fd* fence) = 0;
    // Lets go of the targets drawn to, which are kept for the next time.
    virtual void ReleaseTargets() = 0;
};

}  // namespace aidl::android::hardware::camera::mainline
