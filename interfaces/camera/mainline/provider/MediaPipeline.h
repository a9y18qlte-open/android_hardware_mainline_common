/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <sys/types.h>

#include <cstdint>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "v4l2/DeviceOpeners.h"

namespace aidl::android::hardware::camera::mainline {

// The path from a camera sensor through the stages of a media controller
// pipeline (Qualcomm CAMSS, vimc, ...) to the video node frames are captured
// from.
struct MediaPipeline {
    // One data link of the path.
    struct Hop {
        MediaTopology::Link link;
        // Entity the link leads to, and its pad.
        std::string sink_entity;
        uint32_t sink_pad = 0;
        // Device node of the sink entity: a sub-device for an intermediate
        // stage, empty for the final video node.
        std::string sink_subdev;
        // The pad the sink entity passes the stream on from (next hop's
        // source pad); unused for the video node.
        uint32_t source_pad = 0;
        // The stage converts the format (e.g. debayers): its source pad gets
        // the output code instead of the sink's code.
        bool converter = false;
    };

    // A capture pixel format the pipeline can deliver, and how.
    struct Format {
        uint32_t fourcc = 0;
        // Media bus code the sensor sends.
        uint32_t sensor_code = 0;
        // Code to set on the source pads of converting stages, 0 if none.
        uint32_t output_code = 0;
    };

    // A second path from the same sensor, through an ISP that sends processed
    // frames to a video node of its own (see isp/HardwareIsp.h).
    struct IspPath {
        // The first `shared` hops are those of the main path.
        std::vector<Hop> hops;
        size_t shared = 0;
        // Index of the hop that leads to the ISP.
        size_t isp = 0;
        std::string video_node;
    };

    std::string media_path;
    dev_t media_rdev = 0;
    std::string media_model;
    std::string sensor_entity;
    std::string sensor_subdev;
    uint32_t sensor_pad = 0;
    std::vector<Hop> hops;
    std::string video_node;
    std::vector<Format> formats;
    // For raw Bayer pipelines, when the hardware has one: one path per stage it
    // can branch off at, the last stage first. Not every stage can feed two
    // others at once, which only shows when the links are enabled.
    std::vector<IspPath> isp_paths;
    // V4L2 flash sub-devices linked to the sensor (ancillary links).
    std::vector<std::string> flash_subdevs;
    // V4L2 lens sub-device linked to the sensor (ancillary link), empty if
    // it has a fixed focus.
    std::string lens_subdev;
    // Another path of the same sensor to capture from while this one is taken by
    // another camera: it shares none of the stages one of them can do without.
    // Null if there is none.
    std::shared_ptr<const MediaPipeline> alternative;

    const Format* FindFormat(uint32_t fourcc) const;
    // Names of the entities a stream on this path may use, the sensor and the
    // hardware ISP included.
    std::set<std::string> Entities() const;
};

// Whether cameras can stream through both paths at once.
bool Independent(const MediaPipeline& a, const MediaPipeline& b);

// Whether two cameras can be open at once, on their paths or the alternatives.
bool CanStreamTogether(const MediaPipeline& a, const MediaPipeline& b);

// A camera found behind a media controller: its pipeline, and the formats
// (with sensor frame sizes and intervals) the pipeline delivers.
struct MediaCamera {
    std::shared_ptr<const MediaPipeline> pipeline;
    std::vector<FormatDescription> formats;
    // Sensor that only offers raw Bayer data on every path; needs an ISP.
    bool raw_only = false;
};

// Finds every camera sensor of a media device and the best pipeline to a
// video node for each. Sensors without a usable pipeline are logged and come
// back with an empty `pipeline`. With `software_isp`, raw Bayer only sensors
// get a pipeline delivering raw formats the software ISP reads, when no path
// processes their data, and with `hardware_isp` also the path through one, if
// any. Without `mbus_jpeg`, JPEG_1X8 is not offered.
std::vector<MediaCamera> DiscoverMediaCameras(MediaDevice* media, const DeviceOpeners& open,
                                              bool software_isp = false,
                                              bool mbus_jpeg = true,
                                              bool hardware_isp = true);

// The pixel formats a media bus code can be captured as, ordered by
// preference; empty when unknown.
std::vector<uint32_t> PixelFormatsForMbusCode(uint32_t code);

}  // namespace aidl::android::hardware::camera::mainline
