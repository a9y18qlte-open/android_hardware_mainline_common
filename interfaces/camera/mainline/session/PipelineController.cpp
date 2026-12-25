/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "MainlineCamera_Pipeline"

#include "session/PipelineController.h"

#include <linux/media.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <set>

#include <android-base/logging.h>

#include "isp/HardwareIsp.h"

namespace aidl::android::hardware::camera::mainline {

namespace {

using ::android::base::Error;
using ::android::base::Result;

bool IsEnabled(const MediaTopology::Link& link) {
    return (link.flags & MEDIA_LNK_FL_ENABLED) != 0;
}

bool IsImmutable(const MediaTopology::Link& link) {
    return (link.flags & MEDIA_LNK_FL_IMMUTABLE) != 0;
}

}  // namespace

Result<std::unique_ptr<PipelineController>> PipelineController::Open(
        std::shared_ptr<const MediaPipeline> pipeline, const DeviceOpeners& open) {
    auto media = open.media(pipeline->media_path);
    if (!media.ok()) return media.error();
    auto sensor = open.subdev(pipeline->sensor_subdev);
    if (!sensor.ok()) return sensor.error();
    // Opening the lens powers it up.
    std::unique_ptr<SubDevice> lens;
    if (!pipeline->lens_subdev.empty()) {
        auto opened = open.subdev(pipeline->lens_subdev);
        if (opened.ok()) {
            lens = std::move(*opened);
        } else {
            LOG(WARNING) << pipeline->lens_subdev << ": " << opened.error().message();
        }
    }
    return std::unique_ptr<PipelineController>(
            new PipelineController(std::move(pipeline), open, std::move(*media),
                                   std::move(*sensor), std::move(lens)));
}

PipelineController::PipelineController(std::shared_ptr<const MediaPipeline> pipeline,
                                       DeviceOpeners open, std::unique_ptr<MediaDevice> media,
                                       std::unique_ptr<SubDevice> sensor,
                                       std::unique_ptr<SubDevice> lens)
    : pipeline_(std::move(pipeline)),
      open_(std::move(open)),
      media_(std::move(media)),
      sensor_(std::move(sensor)),
      lens_(std::move(lens)) {}

Result<SubDevice*> PipelineController::Stage(const std::string& path) {
    auto it = stages_.find(path);
    if (it == stages_.end()) {
        auto stage = open_.subdev(path);
        if (!stage.ok()) return stage.error();
        it = stages_.emplace(path, std::move(*stage)).first;
    }
    return it->second.get();
}

Result<void> PipelineController::EnableLink(const MediaPipeline::Hop& hop) {
    const MediaTopology& topology = media_->Topology();
    const MediaTopology::Link* link = nullptr;
    for (const auto& candidate : topology.links) {
        if (candidate.id == hop.link.id) link = &candidate;
    }
    if (link == nullptr) return Error(ENODEV) << "link " << hop.link.id << " is gone";

    // A sink pad takes one stream: disable whatever else feeds it.
    for (const auto& other : topology.links) {
        if (other.id == link->id || other.sink != link->sink || !IsEnabled(other) ||
            IsImmutable(other)) {
            continue;
        }
        if (auto result = media_->SetupLink(other, false); !result.ok()) return result;
    }
    if (!IsEnabled(*link) && !IsImmutable(*link)) {
        if (auto result = media_->SetupLink(*link, true); !result.ok()) return result;
    }
    return {};
}

Result<void> PipelineController::ReadTopology() {
    auto media = open_.media(pipeline_->media_path);
    if (!media.ok()) return media.error();
    media_ = std::move(*media);
    return {};
}

Result<void> PipelineController::EnableLinks(const std::vector<MediaPipeline::Hop>& hops,
                                             size_t first) {
    const MediaTopology& topology = media_->Topology();
    std::set<uint32_t> links;
    std::set<uint32_t> entities;
    for (size_t i = first; i < hops.size(); ++i) {
        links.insert(hops[i].link.id);
        // The stage another path branches off at keeps feeding both.
        if (i == first && first > 0) continue;
        if (const auto* pad = topology.FindPad(hops[i].link.source); pad != nullptr) {
            entities.insert(pad->entity);
        }
    }
    // Branches left enabled would have to be set up to stream as well.
    for (const auto& link : topology.links) {
        const auto* pad = topology.FindPad(link.source);
        if (pad == nullptr || entities.count(pad->entity) == 0 || links.count(link.id) != 0 ||
            !IsEnabled(link) || IsImmutable(link)) {
            continue;
        }
        if (auto result = media_->SetupLink(link, false); !result.ok()) {
            LOG(WARNING) << result.error().message();
        }
    }
    for (size_t i = first; i < hops.size(); ++i) {
        if (auto result = EnableLink(hops[i]); !result.ok()) return result;
    }
    return {};
}

Result<Size> PipelineController::Configure(uint32_t fourcc, Size size) {
    const MediaPipeline::Format* format = pipeline_->FindFormat(fourcc);
    if (format == nullptr) return Error(EINVAL) << "the pipeline does not deliver this format";

    if (auto result = ReadTopology(); !result.ok()) return result.error();
    if (auto result = EnableLinks(pipeline_->hops, 0); !result.ok()) return result.error();

    auto current = sensor_->SetFormat(pipeline_->sensor_pad,
                                      {format->sensor_code, static_cast<uint32_t>(size.width),
                                       static_cast<uint32_t>(size.height)});
    if (!current.ok()) return current.error();
    MbusFormat stream = *current;
    LOG(DEBUG) << pipeline_->sensor_entity << ": 0x" << std::hex << stream.code << std::dec << " "
               << stream.width << "x" << stream.height;

    // Every stage takes what the previous one sends and passes it on,
    // converted where it is a converting stage.
    for (const auto& hop : pipeline_->hops) {
        if (hop.sink_subdev.empty()) break;  // The video node.
        auto stage = Stage(hop.sink_subdev);
        if (!stage.ok()) return stage.error();
        auto sink = (*stage)->SetFormat(hop.sink_pad, stream);
        if (!sink.ok()) return sink.error();

        const uint32_t code =
                hop.converter && format->output_code != 0 ? format->output_code : sink->code;
        auto source = (*stage)->SetFormat(hop.source_pad, {code, sink->width, sink->height});
        if (!source.ok()) {
            // Some stages derive their source format from the sink.
            LOG(DEBUG) << source.error().message();
            source = (*stage)->GetFormat(hop.source_pad);
            if (!source.ok()) return source.error();
        }
        stream = *source;
        LOG(DEBUG) << hop.sink_entity << ": 0x" << std::hex << stream.code << std::dec << " "
                   << stream.width << "x" << stream.height;
    }
    return Size{static_cast<int32_t>(stream.width), static_cast<int32_t>(stream.height)};
}

Result<Size> PipelineController::ConfigureIsp(Size output) {
    std::vector<const MediaPipeline::IspPath*> paths;
    if (isp_path_ != nullptr) paths.push_back(isp_path_);
    for (const auto& path : pipeline_->isp_paths) {
        if (&path != isp_path_) paths.push_back(&path);
    }
    Result<Size> size = Error(EINVAL) << "no hardware ISP";
    for (const auto* path : paths) {
        if (auto result = ReadTopology(); !result.ok()) return result.error();
        isp_path_ = path;
        size = SetUpIsp(*path, output);
        if (size.ok()) return size;
        LOG(DEBUG) << size.error().message();
        DisableIsp();
    }
    isp_path_ = nullptr;
    return size;
}

Result<Size> PipelineController::SetUpIsp(const MediaPipeline::IspPath& isp, Size output) {
    if (auto result = EnableLinks(isp.hops, isp.shared); !result.ok()) return result.error();

    const auto& branch = isp.hops[isp.shared - 1];
    auto last = Stage(branch.sink_subdev);
    if (!last.ok()) return last.error();
    auto stream = (*last)->GetFormat(branch.source_pad);
    if (!stream.ok()) return stream.error();

    const MbusFormat input = *stream;
    Size requested = output;
    for (int attempt = 0; attempt < 2; ++attempt) {
        stream = input;
        for (size_t i = isp.shared; i + 1 < isp.hops.size(); ++i) {
            const auto& hop = isp.hops[i];
            auto stage = Stage(hop.sink_subdev);
            if (!stage.ok()) return stage.error();
            auto sink = (*stage)->SetFormat(hop.sink_pad, *stream);
            if (!sink.ok()) return sink.error();
            if (i == isp.isp) {
                isp_controls_ = *stage;
                stream = (*stage)->SetScaledSize(hop.sink_pad, hop.source_pad,
                                                 {HardwareIsp::kOutputCode,
                                                  static_cast<uint32_t>(requested.width),
                                                  static_cast<uint32_t>(requested.height)});
            } else {
                stream = (*stage)->SetFormat(hop.source_pad, *sink);
                if (!stream.ok()) stream = (*stage)->GetFormat(hop.source_pad);
            }
            if (!stream.ok()) return stream.error();
            LOG(DEBUG) << hop.sink_entity << ": 0x" << std::hex << stream->code << std::dec << " "
                       << stream->width << "x" << stream->height;
        }

        if (isp_device_ == nullptr || isp_device_->Info().path != isp.video_node) {
            auto device = open_.video(isp.video_node);
            if (!device.ok()) return device.error();
            isp_device_ = std::move(*device);
        }
        auto format = isp_device_->SetFormat(HardwareIsp::kOutputFormat, stream->width,
                                             stream->height);
        if (!format.ok()) return format.error();
        if (format->fourcc != HardwareIsp::kOutputFormat || format->width != stream->width ||
            format->height != stream->height) {
            return Error(EINVAL) << isp.video_node << ": does not take " << stream->width << "x"
                                 << stream->height;
        }
        if (format->planes.size() == 1) {
            const auto& plane = format->planes[0];
            const size_t stride = plane.bytes_per_line > 0 ? plane.bytes_per_line : format->width;
            const size_t required =
                    stride * (static_cast<size_t>(format->height) + (format->height + 1) / 2);
            if (plane.size_image < required) {
                const int32_t max_rows = static_cast<int32_t>(plane.size_image / stride);
                const int32_t max_height = (max_rows * 2 / 3) & ~3;
                if (attempt == 0 && max_height >= 4 &&
                    max_height < static_cast<int32_t>(format->height) && output.height > 0) {
                    const int32_t scaled_width = static_cast<int32_t>(std::lround(
                            static_cast<double>(output.width) * max_height / output.height));
                    const int32_t max_width = static_cast<int32_t>(input.width) & ~15;
                    const int32_t aligned_width =
                            std::clamp((scaled_width + 8) & ~15, 16, std::max(16, max_width));
                    LOG(WARNING) << isp.video_node << ": " << format->width << "x" << format->height
                                 << " buffer is " << plane.size_image << " bytes (need "
                                 << required << "), retrying " << aligned_width << "x"
                                 << max_height;
                    requested = {aligned_width, max_height};
                    continue;
                }
                return Error(EINVAL) << isp.video_node << ": " << format->width << "x"
                                     << format->height << " buffer is " << plane.size_image
                                     << " bytes (need " << required << ")";
            }
        }
        isp_format_ = *format;
        return Size{static_cast<int32_t>(format->width), static_cast<int32_t>(format->height)};
    }
    return Error(EINVAL) << isp.video_node << ": failed to fit hardware ISP format";
}

void PipelineController::DisableIsp() {
    if (isp_path_ == nullptr) return;
    const auto& isp = *isp_path_;
    for (size_t i = isp.shared; i < isp.hops.size(); ++i) {
        if (IsImmutable(isp.hops[i].link)) continue;
        if (auto result = media_->SetupLink(isp.hops[i].link, false); !result.ok()) {
            LOG(WARNING) << result.error().message();
        }
    }
}

Result<Fraction> PipelineController::SetFrameInterval(const Fraction& interval) {
    return sensor_->SetFrameInterval(pipeline_->sensor_pad, interval);
}

}  // namespace aidl::android::hardware::camera::mainline
