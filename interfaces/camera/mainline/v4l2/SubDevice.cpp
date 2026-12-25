/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "MainlineCamera_SubDevice"

#include "v4l2/SubDevice.h"

#include <fcntl.h>
#include <linux/media-bus-format.h>
#include <linux/v4l2-subdev.h>
#include <unistd.h>

#include <algorithm>

#include <android-base/logging.h>
#include <android-base/unique_fd.h>

namespace aidl::android::hardware::camera::mainline {

namespace {

using ::android::base::ErrnoError;
using ::android::base::Error;
using ::android::base::Result;
using ::android::base::unique_fd;

bool IntervalLess(const Fraction& a, const Fraction& b) {
    return static_cast<uint64_t>(a.numerator) * b.denominator <
           static_cast<uint64_t>(b.numerator) * a.denominator;
}

class V4l2SubDevice : public SubDevice {
  public:
    V4l2SubDevice(unique_fd fd, std::string path) : fd_(std::move(fd)), path_(std::move(path)) {}

    const std::string& Path() const override { return path_; }

    bool HasControl(uint32_t id) override { return HasV4l2Control(fd_.get(), id); }
    std::optional<int32_t> GetControl(uint32_t id) override {
        return GetV4l2Control(fd_.get(), id);
    }
    std::optional<ControlRange> GetControlRange(uint32_t id) override {
        return GetV4l2ControlRange(fd_.get(), id);
    }
    bool SetControl(uint32_t id, int32_t value) override {
        return SetV4l2Control(fd_.get(), path_.c_str(), id, value);
    }
    bool SetControls(const std::vector<ControlValue>& controls) override {
        return SetV4l2Controls(fd_.get(), path_.c_str(), controls);
    }

    std::vector<uint32_t> EnumerateCodes(uint32_t pad) override {
        std::vector<uint32_t> codes;
        for (uint32_t index = 0;; ++index) {
            v4l2_subdev_mbus_code_enum code = {};
            code.pad = pad;
            code.index = index;
            code.which = V4L2_SUBDEV_FORMAT_ACTIVE;
            if (Xioctl(fd_.get(), VIDIOC_SUBDEV_ENUM_MBUS_CODE, &code) != 0) break;
            codes.push_back(code.code);
        }
        return codes;
    }

    std::vector<FrameSize> EnumerateSizes(uint32_t pad, uint32_t code) override {
        std::vector<FrameSize> sizes;
        for (uint32_t index = 0;; ++index) {
            v4l2_subdev_frame_size_enum size = {};
            size.pad = pad;
            size.index = index;
            size.code = code;
            size.which = V4L2_SUBDEV_FORMAT_ACTIVE;
            if (Xioctl(fd_.get(), VIDIOC_SUBDEV_ENUM_FRAME_SIZE, &size) != 0) break;
            // Sensors list discrete modes (min == max); take the maximum of a
            // range, which is the full mode.
            FrameSize frame = {size.max_width, size.max_height, {}};
            frame.intervals = EnumerateIntervals(pad, code, frame.width, frame.height);
            sizes.push_back(std::move(frame));
        }
        SetFields(pad, code, &sizes);
        return sizes;
    }

    Result<MbusFormat> GetFormat(uint32_t pad) override {
        v4l2_subdev_format format = {};
        format.pad = pad;
        format.which = V4L2_SUBDEV_FORMAT_ACTIVE;
        if (Xioctl(fd_.get(), VIDIOC_SUBDEV_G_FMT, &format) != 0) {
            return ErrnoError() << path_ << ": VIDIOC_SUBDEV_G_FMT pad " << pad;
        }
        return MbusFormat{format.format.code, format.format.width, format.format.height};
    }

    Result<MbusFormat> SetFormat(uint32_t pad, const MbusFormat& requested) override {
        v4l2_subdev_format format = {};
        format.pad = pad;
        format.which = V4L2_SUBDEV_FORMAT_ACTIVE;
        format.format.code = requested.code;
        format.format.width = requested.width;
        format.format.height = requested.height;
        format.format.field = V4L2_FIELD_NONE;
        if (Xioctl(fd_.get(), VIDIOC_SUBDEV_S_FMT, &format) != 0) {
            return ErrnoError() << path_ << ": VIDIOC_SUBDEV_S_FMT pad " << pad << " code 0x"
                                << std::hex << requested.code << std::dec << " " << requested.width
                                << "x" << requested.height;
        }
        return MbusFormat{format.format.code, format.format.width, format.format.height};
    }

    Result<MbusFormat> SetScaledSize(uint32_t sink_pad, uint32_t source_pad,
                                     const MbusFormat& output) override {
        v4l2_subdev_selection selection = {};
        selection.which = V4L2_SUBDEV_FORMAT_ACTIVE;
        selection.pad = sink_pad;
        selection.target = V4L2_SEL_TGT_COMPOSE;
        selection.r.width = output.width;
        selection.r.height = output.height;
        if (Xioctl(fd_.get(), VIDIOC_SUBDEV_S_SELECTION, &selection) != 0) {
            return ErrnoError() << path_ << ": VIDIOC_SUBDEV_S_SELECTION pad " << sink_pad;
        }
        return SetFormat(source_pad, {output.code, selection.r.width, selection.r.height});
    }

    Result<Fraction> SetFrameInterval(uint32_t pad, const Fraction& requested) override {
        v4l2_subdev_frame_interval interval = {};
        interval.pad = pad;
        interval.which = V4L2_SUBDEV_FORMAT_ACTIVE;
        interval.interval.numerator = requested.numerator;
        interval.interval.denominator = requested.denominator;
        if (Xioctl(fd_.get(), VIDIOC_SUBDEV_S_FRAME_INTERVAL, &interval) != 0) {
            return ErrnoError() << path_ << ": VIDIOC_SUBDEV_S_FRAME_INTERVAL";
        }
        return Fraction{interval.interval.numerator, interval.interval.denominator};
    }

  private:
    std::vector<Fraction> EnumerateIntervals(uint32_t pad, uint32_t code, uint32_t width,
                                             uint32_t height) {
        std::vector<Fraction> intervals;
        for (uint32_t index = 0;; ++index) {
            v4l2_subdev_frame_interval_enum interval = {};
            interval.pad = pad;
            interval.index = index;
            interval.code = code;
            interval.width = width;
            interval.height = height;
            interval.which = V4L2_SUBDEV_FORMAT_ACTIVE;
            if (Xioctl(fd_.get(), VIDIOC_SUBDEV_ENUM_FRAME_INTERVAL, &interval) != 0) break;
            if (interval.interval.numerator == 0 || interval.interval.denominator == 0) continue;
            intervals.push_back({interval.interval.numerator, interval.interval.denominator});
        }
        std::sort(intervals.begin(), intervals.end(), IntervalLess);
        return intervals;
    }

    // Fills in what part of the sensor each size reads out, without changing
    // the active format. They stay as they are if the sensor does not tell.
    void SetFields(uint32_t pad, uint32_t code, std::vector<FrameSize>* sizes) {
        std::vector<v4l2_rect> crops;
        v4l2_rect full = {};
        for (const auto& size : *sizes) {
            v4l2_subdev_format format = {};
            format.pad = pad;
            format.which = V4L2_SUBDEV_FORMAT_TRY;
            format.format.code = code;
            format.format.width = size.width;
            format.format.height = size.height;
            format.format.field = V4L2_FIELD_NONE;
            v4l2_subdev_selection selection = {};
            selection.which = V4L2_SUBDEV_FORMAT_TRY;
            selection.pad = pad;
            selection.target = V4L2_SEL_TGT_CROP;
            if (Xioctl(fd_.get(), VIDIOC_SUBDEV_S_FMT, &format) != 0 ||
                format.format.width != size.width || format.format.height != size.height ||
                Xioctl(fd_.get(), VIDIOC_SUBDEV_G_SELECTION, &selection) != 0 ||
                selection.r.width == 0 || selection.r.height == 0) {
                return;
            }
            crops.push_back(selection.r);
            if (static_cast<uint64_t>(selection.r.width) * selection.r.height >
                static_cast<uint64_t>(full.width) * full.height) {
                full = selection.r;
            }
        }
        for (size_t i = 0; i < crops.size(); ++i) {
            const double x0 = std::clamp(
                    static_cast<double>(crops[i].left - full.left) / full.width, 0.0, 1.0);
            const double y0 = std::clamp(
                    static_cast<double>(crops[i].top - full.top) / full.height, 0.0, 1.0);
            (*sizes)[i].field = {
                    x0, y0, std::min(static_cast<double>(crops[i].width) / full.width, 1.0 - x0),
                    std::min(static_cast<double>(crops[i].height) / full.height, 1.0 - y0)};
        }
    }

    unique_fd fd_;
    std::string path_;
};

}  // namespace

bool IsBayerMbusCode(uint32_t code) {
    // MEDIA_BUS_FMT_SBGGR8_1X8 (0x3001) and following.
    return (code & 0xf000) == 0x3000;
}

Result<std::unique_ptr<SubDevice>> OpenSubDevice(const std::string& path) {
    unique_fd fd(TEMP_FAILURE_RETRY(open(path.c_str(), O_RDWR | O_CLOEXEC)));
    if (fd.get() < 0) return ErrnoError() << "open " << path;
    std::unique_ptr<SubDevice> device = std::make_unique<V4l2SubDevice>(std::move(fd), path);
    return device;
}

}  // namespace aidl::android::hardware::camera::mainline
