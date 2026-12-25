/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "MainlineCamera_FaceFinder"

#include "face/FaceFinder.h"

#include <algorithm>
#include <cstdlib>

#include <android-base/logging.h>

extern "C" {
#include <fd_emb_sdk.h>
}

namespace aidl::android::hardware::camera::mainline {

namespace {

// The fastest one of the three models there are.
constexpr uint8_t kModel[] = {
#include <RFFspeed_501.inc>
};

constexpr double kOne = 1 << 16;            // s16p16
constexpr double kConfidenceOne = 1 << 24;  // s8p24

class NevenFaceFinder : public FaceFinder {
  public:
    explicit NevenFaceFinder(int32_t max_side) : max_side_(max_side) {}
    ~NevenFaceFinder() override { Close(); }

    std::vector<FoundFace> Find(const GrayImage& image, const Rect& window, int min_eyes,
                                int max_eyes) override {
        const Size& size = image.size;
        if (size.width <= 0 || size.height <= 0 || size.width > max_side_ ||
            size.height > max_side_ || size.width % 2 != 0 ||
            image.data.size() < static_cast<size_t>(size.width) * size.height) {
            return {};
        }
        // Errors stay until everything is set up anew.
        if (sdk_ == nullptr && !Open()) {
            Close();
            return {};
        }
        std::vector<FoundFace> faces;
        if (!Search(image, window, min_eyes, max_eyes, &faces)) {
            LOG(WARNING) << "cannot look for faces in " << size.width << "x" << size.height;
            Close();
            return {};
        }
        return faces;
    }

  private:
    bool Open() {
        btk_SDKCreateParam sdk = btk_SDK_defaultParam();
        sdk.fpMalloc = malloc;
        sdk.fpFree = free;
        sdk.maxImageWidth = max_side_;
        sdk.maxImageHeight = max_side_;
        if (btk_SDK_create(&sdk, &sdk_) != btk_STATUS_OK) return false;
        const btk_DCRCreateParam image = btk_DCR_defaultParam();
        if (btk_DCR_create(sdk_, &image, &image_) != btk_STATUS_OK) return false;
        btk_FaceFinderCreateParam finder = btk_FaceFinder_defaultParam();
        finder.pModuleParam = const_cast<uint8_t*>(kModel);
        finder.moduleParamSize = sizeof(kModel);
        return btk_FaceFinder_create(sdk_, &finder, &finder_) == btk_STATUS_OK;
    }

    void Close() {
        if (finder_ != nullptr) btk_FaceFinder_close(finder_);
        if (image_ != nullptr) btk_DCR_close(image_);
        if (sdk_ != nullptr) btk_SDK_close(sdk_);
        finder_ = nullptr;
        image_ = nullptr;
        sdk_ = nullptr;
    }

    bool Search(const GrayImage& image, const Rect& window, int min_eyes, int max_eyes,
                std::vector<FoundFace>* faces) {
        const int32_t left = std::clamp(window.x, 0, image.size.width) / 2 * 2;
        const int32_t top = std::clamp(window.y, 0, image.size.height);
        const int32_t right = std::clamp(window.x + window.width, 0, image.size.width) / 2 * 2;
        const int32_t bottom = std::clamp(window.y + window.height, 0, image.size.height);
        // Nothing fits into less.
        const int32_t smallest = 3 * std::max(min_eyes, 1);
        if (right - left < smallest || bottom - top < smallest) return true;
        btk_Rect rect = {};
        rect.xMin = left << 16;
        rect.yMin = top << 16;
        rect.xMax = right << 16;
        rect.yMax = bottom << 16;
        if (btk_FaceFinder_setRange(finder_, std::max(min_eyes, 1),
                                    std::max(max_eyes, min_eyes + 1)) != btk_STATUS_OK ||
            btk_DCR_assignImageROI(image_, image.data.data(), image.size.width, image.size.height,
                                   &rect) != btk_STATUS_OK ||
            btk_FaceFinder_putDCR(finder_, image_) != btk_STATUS_OK) {
            return false;
        }
        while (btk_FaceFinder_faces(finder_) > 0) {
            btk_Node one, other;
            if (btk_FaceFinder_getDCR(finder_, image_) != btk_STATUS_OK ||
                btk_DCR_getNode(image_, 0, &one) != btk_STATUS_OK ||
                btk_DCR_getNode(image_, 1, &other) != btk_STATUS_OK) {
                return false;
            }
            faces->push_back({.x = (static_cast<double>(one.x) + other.x) / 2 / kOne,
                              .y = (static_cast<double>(one.y) + other.y) / 2 / kOne,
                              .eyes = std::abs(static_cast<double>(other.x) - one.x) / kOne,
                              .confidence = btk_DCR_confidence(image_) / kConfidenceOne});
        }
        return true;
    }

    const int32_t max_side_;
    btk_HSDK sdk_ = nullptr;
    btk_HDCR image_ = nullptr;
    btk_HFaceFinder finder_ = nullptr;
};

}  // namespace

std::unique_ptr<FaceFinder> FaceFinder::Create(int32_t max_side) {
    return std::make_unique<NevenFaceFinder>(max_side);
}

}  // namespace aidl::android::hardware::camera::mainline
