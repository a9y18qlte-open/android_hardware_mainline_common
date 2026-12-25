/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#include <linux/media-bus-format.h>
#include <linux/media.h>
#include <linux/videodev2.h>

#include <gtest/gtest.h>

#include "isp/HardwareIsp.h"
#include "provider/MediaPipeline.h"
#include "provider/PipelineAllocator.h"
#include "session/PipelineController.h"
#include "tests/FakeMedia.h"

namespace aidl::android::hardware::camera::mainline {
namespace {

constexpr uint32_t kEnabled = MEDIA_LNK_FL_ENABLED;
constexpr uint32_t kImmutable = MEDIA_LNK_FL_IMMUTABLE;
constexpr uint32_t kStage = MEDIA_ENT_F_PROC_VIDEO_PIXEL_FORMATTER;

// Like CAMSS of the SDM660: three CSIPHYs, the last two with two sensors each,
// four CSIDs, four ISPIF lines that feed one VFE line each, and two VFEs with
// three raw lines and one through the ISP.
class ConcurrentCamerasTest : public ::testing::Test {
  protected:
    void Build(int csids, int ispifs, int vfes) {
        std::vector<uint32_t> csiphy;
        std::vector<uint32_t> csid;
        std::vector<uint32_t> ispif;
        for (int i = 0; i < 3; ++i) csiphy.push_back(Stage("msm_csiphy" + std::to_string(i)));
        const int receivers[] = {0, 1, 1, 2, 2};
        for (int i = 0; i < 5; ++i) {
            const std::string node = NextSubdev();
            const uint32_t sensor = graph_.AddEntity("sensor" + std::to_string(i),
                                                     MEDIA_ENT_F_CAM_SENSOR, node, 0, 1);
            // Only one of two sensors can be connected.
            graph_.AddLink(sensor, 0, csiphy[receivers[i]], 0,
                           i == 0 ? kEnabled | kImmutable : 0);
            graph_.SubDevice(node).codes[0] = {MEDIA_BUS_FMT_SRGGB10_1X10};
            graph_.SubDevice(node).sizes[{0, MEDIA_BUS_FMT_SRGGB10_1X10}] = {{64, 48, {{1, 30}}}};
        }
        for (int i = 0; i < csids; ++i) csid.push_back(Stage("msm_csid" + std::to_string(i)));
        for (int i = 0; i < ispifs; ++i) {
            ispif.push_back(Stage("msm_ispif" + std::to_string(i)));
            graph_.SetExclusiveSource(ispif.back());
        }
        for (const uint32_t from : csiphy) {
            for (const uint32_t to : csid) {
                graph_.AddLink(from, 1, to, 0, Left(from == csiphy[0] && to == csid.back()));
            }
        }
        for (const uint32_t from : csid) {
            for (const uint32_t to : ispif) {
                graph_.AddLink(from, 1, to, 0, Left(from == csid.back() && to == ispif.back()));
            }
        }
        int video = 0;
        for (int vfe = 0; vfe < vfes; ++vfe) {
            const std::string name = "msm_vfe" + std::to_string(vfe);
            for (int line = 0; line < 4; ++line) {
                const bool pix = line == 3;
                const uint32_t stage =
                        Stage(name + (pix ? "_pix" : "_rdi" + std::to_string(line)));
                for (const uint32_t from : ispif) {
                    graph_.AddLink(from, 1, stage, 0,
                                   Left(from == ispif.back() && vfe == vfes - 1 && line == 0));
                }
                const std::string node = "/dev/video" + std::to_string(video++);
                const uint32_t capture = graph_.AddEntity(name + "_video" + std::to_string(line),
                                                          MEDIA_ENT_F_IO_V4L, node, 1, 0);
                graph_.AddLink(stage, 1, capture, 0, kEnabled | kImmutable);
                FormatDescription format;
                if (pix) {
                    graph_.SubDevice(last_subdev_).controls[HardwareIsp::kBlackLevel] = 0;
                    format.fourcc = HardwareIsp::kOutputFormat;
                    graph_.SetVideoFormats(node, HardwareIsp::kOutputCode, {format});
                } else {
                    format.fourcc = V4L2_PIX_FMT_SRGGB10P;
                    graph_.SetVideoFormats(node, MEDIA_BUS_FMT_SRGGB10_1X10, {format});
                }
            }
        }
    }

    std::vector<std::shared_ptr<const MediaPipeline>> Discover() {
        auto open = graph_.Openers();
        auto media = open.media("/dev/media0");
        EXPECT_TRUE(media.ok());
        std::vector<std::shared_ptr<const MediaPipeline>> pipelines;
        for (auto& camera : DiscoverMediaCameras(media->get(), open, /*software_isp=*/true)) {
            pipelines.push_back(camera.pipeline);
        }
        EXPECT_EQ(pipelines.size(), 5u);
        return pipelines;
    }

    std::string NextSubdev() {
        last_subdev_ = "/dev/v4l-subdev" + std::to_string(subdevs_++);
        return last_subdev_;
    }

    uint32_t Stage(const std::string& name) {
        return graph_.AddEntity(name, kStage, NextSubdev(), 1, 1);
    }

    // Flags of a link that another program may have left enabled.
    uint32_t Left(bool enabled) const { return links_left_ && enabled ? kEnabled : 0; }

    bool links_left_ = false;
    FakeMediaGraph graph_;
    int subdevs_ = 0;
    std::string last_subdev_;
};

TEST_F(ConcurrentCamerasTest, EveryCameraGetsAPathPerVfe) {
    Build(4, 4, 2);
    for (const auto& pipeline : Discover()) {
        ASSERT_NE(pipeline, nullptr);
        EXPECT_EQ(pipeline->hops.back().sink_entity, "msm_vfe0_video0");
        ASSERT_NE(pipeline->alternative, nullptr);
        EXPECT_EQ(pipeline->alternative->hops.back().sink_entity, "msm_vfe1_video0");
        EXPECT_EQ(pipeline->alternative->alternative, nullptr);
        for (const auto& path : pipeline->isp_paths) {
            EXPECT_EQ(path.hops.back().sink_entity, "msm_vfe0_video3");
        }
        ASSERT_FALSE(pipeline->alternative->isp_paths.empty());
        for (const auto& path : pipeline->alternative->isp_paths) {
            EXPECT_EQ(path.hops.back().sink_entity, "msm_vfe1_video3");
        }
        // They share the CSI receiver only.
        std::vector<std::string> shared;
        const auto entities = pipeline->alternative->Entities();
        for (const auto& entity : pipeline->Entities()) {
            if (entities.count(entity) != 0) shared.push_back(entity);
        }
        EXPECT_EQ(shared, (std::vector<std::string>{pipeline->hops[0].sink_entity,
                                                    pipeline->sensor_entity}));
    }
}

TEST_F(ConcurrentCamerasTest, LinksLeftEnabledDoNotMatter) {
    links_left_ = true;
    Build(4, 4, 2);
    const auto pipelines = Discover();
    EXPECT_TRUE(CanStreamTogether(*pipelines[0], *pipelines[1]));
    EXPECT_TRUE(CanStreamTogether(*pipelines[0], *pipelines[2]));
    EXPECT_TRUE(CanStreamTogether(*pipelines[0], *pipelines[3]));
    EXPECT_TRUE(CanStreamTogether(*pipelines[2], *pipelines[3]));
}

TEST_F(ConcurrentCamerasTest, SharedReceiverConflicts) {
    Build(4, 4, 2);
    const auto pipelines = Discover();
    for (size_t i = 0; i < 5; ++i) {
        for (size_t j = 0; j < 5; ++j) {
            const bool conflict = i == j || (i == 1 && j == 2) || (i == 2 && j == 1) ||
                                  (i == 3 && j == 4) || (i == 4 && j == 3);
            EXPECT_EQ(CanStreamTogether(*pipelines[i], *pipelines[j]), !conflict)
                    << i << " and " << j;
        }
    }
}

TEST_F(ConcurrentCamerasTest, OneAtATimeWithoutEnoughStages) {
    Build(1, 4, 2);
    const auto pipelines = Discover();
    for (const auto& a : pipelines) {
        for (const auto& b : pipelines) EXPECT_FALSE(CanStreamTogether(*a, *b));
    }
}

TEST_F(ConcurrentCamerasTest, AllocatorKeepsCamerasApart) {
    Build(4, 4, 2);
    const auto pipelines = Discover();
    auto allocator = std::make_shared<PipelineAllocator>();
    auto front = allocator->Acquire(pipelines[1]);
    ASSERT_NE(front, nullptr);
    EXPECT_EQ(front->pipeline(), pipelines[1]);
    // On the same receiver.
    EXPECT_EQ(allocator->Acquire(pipelines[2]), nullptr);
    auto main = allocator->Acquire(pipelines[0]);
    ASSERT_NE(main, nullptr);
    EXPECT_EQ(main->pipeline(), pipelines[0]->alternative);
    // Both paths are taken.
    EXPECT_EQ(allocator->Acquire(pipelines[3]), nullptr);
    front.reset();
    auto tele = allocator->Acquire(pipelines[3]);
    ASSERT_NE(tele, nullptr);
    EXPECT_EQ(tele->pipeline(), pipelines[3]);
}

TEST_F(ConcurrentCamerasTest, SettingUpOneLeavesTheOtherAlone) {
    Build(4, 4, 2);
    const auto pipelines = Discover();
    const auto open = graph_.Openers();
    auto enabled = [&](const MediaPipeline& pipeline) {
        for (const auto& hop : pipeline.hops) {
            for (const auto& link : graph_.topology().links) {
                if (link.id == hop.link.id && !(link.flags & MEDIA_LNK_FL_ENABLED)) return false;
            }
        }
        return true;
    };
    auto first = PipelineController::Open(pipelines[2], open);
    auto second = PipelineController::Open(pipelines[0]->alternative, open);
    ASSERT_TRUE(first.ok() && second.ok());
    for (int round = 0; round < 2; ++round) {
        ASSERT_TRUE((*first)->Configure(V4L2_PIX_FMT_SRGGB10P, {64, 48}).ok());
        ASSERT_TRUE((*first)->ConfigureIsp({32, 24}).ok());
        ASSERT_TRUE((*second)->Configure(V4L2_PIX_FMT_SRGGB10P, {64, 48}).ok());
        ASSERT_TRUE((*second)->ConfigureIsp({32, 24}).ok());
        EXPECT_TRUE(enabled(*pipelines[2]));
        EXPECT_TRUE(enabled(*pipelines[0]->alternative));
    }
    // The camera that was open before leaves its path to the next one.
    (*first)->DisableIsp();
    auto third = PipelineController::Open(pipelines[4], open);
    ASSERT_TRUE(third.ok());
    ASSERT_TRUE((*third)->Configure(V4L2_PIX_FMT_SRGGB10P, {64, 48}).ok());
    EXPECT_TRUE(enabled(*pipelines[4]));
    EXPECT_TRUE(enabled(*pipelines[0]->alternative));
    EXPECT_FALSE(enabled(*pipelines[2]));
}

}  // namespace
}  // namespace aidl::android::hardware::camera::mainline
