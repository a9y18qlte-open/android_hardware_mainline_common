/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <condition_variable>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <aidl/android/hardware/camera/common/Status.h>
#include <aidl/android/hardware/camera/device/BnCameraDeviceSession.h>
#include <aidl/android/hardware/camera/device/ICameraDeviceCallback.h>
#include <android-base/unique_fd.h>
#include <fmq/AidlMessageQueue.h>

#include "convert/Image.h"
#include "convert/ViewMatch.h"
#include "device/CameraDescription.h"
#include "device/LensSet.h"
#include "face/FaceDetector.h"
#include "face/PriorityFace.h"
#include "flash/Flash.h"
#include "jpeg/JpegOutput.h"
#include "provider/PipelineAllocator.h"
#include "session/FlashControl.h"
#include "session/GraphicBuffers.h"
#include "session/SessionLens.h"
#include "session/StandbyLens.h"
#include "stab/VideoStabilization.h"
#include "utils/Metadata.h"

namespace aidl::android::hardware::camera::mainline {

// A capture session: accepts requests on binder threads and processes them
// in order on its own worker thread, one captured frame per request.
class CameraDeviceSession : public device::BnCameraDeviceSession {
  public:
    // Opens the capture device. Returns nullptr (and the reason in `status`)
    // on failure. `flash` is the camera's flash, if it has one; the caller
    // acquired it, the session releases it when it closes. `pipelines` finds a
    // path through the media device next to those of the other open cameras;
    // without it the camera's first one is used.
    static std::shared_ptr<CameraDeviceSession> Create(
            std::string name, std::shared_ptr<const CameraDescription> description,
            std::shared_ptr<device::ICameraDeviceCallback> callback, const DeviceOpeners& open,
            std::shared_ptr<GraphicBuffers> buffers,
            ::aidl::android::hardware::camera::common::Status* status,
            std::shared_ptr<Flash> flash = nullptr,
            std::shared_ptr<PipelineAllocator> pipelines = nullptr);

    // Use Create(); public for ndk::SharedRefBase::make() only.
    CameraDeviceSession(std::string name, std::shared_ptr<const CameraDescription> description,
                        std::shared_ptr<device::ICameraDeviceCallback> callback,
                        std::unique_ptr<SessionLens> lens, const DeviceOpeners& open,
                        std::shared_ptr<PipelineAllocator> pipelines,
                        std::shared_ptr<GraphicBuffers> buffers, std::shared_ptr<Flash> flash);
    ~CameraDeviceSession() override;

    bool IsClosed();

    // ICameraDeviceSession
    ::ndk::ScopedAStatus close() override;
    ::ndk::ScopedAStatus configureStreams(const device::StreamConfiguration& config,
                                          std::vector<device::HalStream>* streams) override;
    ::ndk::ScopedAStatus constructDefaultRequestSettings(device::RequestTemplate type,
                                                         device::CameraMetadata* settings) override;
    ::ndk::ScopedAStatus flush() override;
    ::ndk::ScopedAStatus getCaptureRequestMetadataQueue(
            ::aidl::android::hardware::common::fmq::MQDescriptor<
                    int8_t, ::aidl::android::hardware::common::fmq::SynchronizedReadWrite>* queue)
            override;
    ::ndk::ScopedAStatus getCaptureResultMetadataQueue(
            ::aidl::android::hardware::common::fmq::MQDescriptor<
                    int8_t, ::aidl::android::hardware::common::fmq::SynchronizedReadWrite>* queue)
            override;
    ::ndk::ScopedAStatus isReconfigurationRequired(const device::CameraMetadata& old_params,
                                                   const device::CameraMetadata& new_params,
                                                   bool* required) override;
    ::ndk::ScopedAStatus processCaptureRequest(const std::vector<device::CaptureRequest>& requests,
                                               const std::vector<device::BufferCache>& caches,
                                               int32_t* processed) override;
    ::ndk::ScopedAStatus signalStreamFlush(const std::vector<int32_t>& stream_ids,
                                           int32_t stream_config_counter) override;
    ::ndk::ScopedAStatus switchToOffline(
            const std::vector<int32_t>& streams, device::CameraOfflineSessionInfo* info,
            std::shared_ptr<device::ICameraOfflineSession>* session) override;
    ::ndk::ScopedAStatus repeatingRequestEnd(int32_t frame_number,
                                             const std::vector<int32_t>& stream_ids) override;
    ::ndk::ScopedAStatus configureStreamsV2(const device::StreamConfiguration& config,
                                            device::ConfigureStreamsRet* result) override;

  private:
    using MetadataQueue = ::android::AidlMessageQueue<
            int8_t, ::aidl::android::hardware::common::fmq::SynchronizedReadWrite>;

    // A configured output stream, with the format the buffers really have.
    struct OutputStream {
        Size size;
        ::aidl::android::hardware::graphics::common::PixelFormat format;
        // Bytes of a BLOB (JPEG) buffer, 0 for other formats.
        int32_t buffer_size = 0;
        // Set for images of that lens of a logical multi-camera.
        std::optional<size_t> lens;
    };

    // One output buffer of a request.
    struct OutputBuffer {
        int32_t stream_id = -1;
        int64_t buffer_id = 0;
        OutputStream stream;
        buffer_handle_t handle = nullptr;
        ::android::base::unique_fd acquire_fence;
    };

    struct PendingRequest {
        int32_t frame_number = 0;
        std::shared_ptr<const Metadata> settings;
        std::vector<OutputBuffer> outputs;
    };

    // Checks a request and turns it into a PendingRequest; binder thread.
    ::aidl::android::hardware::camera::common::Status Prepare(const device::CaptureRequest& request,
                                                              PendingRequest* pending);
    void FreeBuffersLocked(const std::vector<device::BufferCache>& caches);
    void FreeAllBuffersLocked();

    // Worker thread.
    void Run();
    void Process(PendingRequest& request, uint8_t pipeline_depth);
    // Of the lens in use.
    CaptureStream& capture() const { return lens_->stream(); }
    const CameraDescription& camera() const { return lens_->description(); }
    // The camera behind a lens of a logical multi-camera.
    const std::shared_ptr<const CameraDescription>& LensDescription(size_t lens) const;
    // How to capture `config` with a camera, stabilised or not, in `mode` if that is known already.
    SessionLens::Plan PlanLens(const CameraDescription& description, const std::optional<CaptureMode>& mode,
                               const device::StreamConfiguration& config, bool stabilize) const;
    // The settings of a request for a lens, with the zoom it reports.
    RequestSettings LensSettings(const Metadata& settings, size_t lens) const;
    // For a logical multi-camera: makes the lens the one in use that suits the
    // zoom ratio of a request best, as soon as it is ready, and keeps the next
    // one ready.
    void SelectLens(const Metadata& settings);
    // Changes over to a lens without having it ready.
    void OpenLens(size_t lens);
    void StartStandby(size_t lens, const Metadata& settings, std::unique_ptr<SessionLens> opened);
    // The settings of a request for images of a single lens, which show all of its
    // field of view.
    RequestSettings PhysicalSettings(const Metadata& settings, size_t lens) const;
    // Makes the lens on standby the one in use, and the other way round.
    void TakeOver(const Metadata& settings);
    // For the first image of a lens that took over, of which `region` would be
    // shown: finds out how far it looks from the lens before. Returns what to
    // show, which moves to where it should be with the next frames.
    Rect AlignView(const Metadata& settings, const Rect& region);
    // AF state of a lens that can not focus, for a camera that has others.
    uint8_t FixedFocusState(const RequestSettings& settings);
    // The camera does not work any more: tells the framework.
    void LoseDevice();
    // Lights the flash or turns it off.
    void LightFlash(bool lit);
    // Whether the last frame was exposed as the flash is now.
    bool HasCurrentLight() const;
    // Captures frames, with the flash as it is, until one tells the exposure and
    // `until_ns` (CLOCK_MONOTONIC) is over.
    std::optional<Measurement> MeterLight(const RequestSettings& settings, int64_t until_ns);
    // Captures the frame of a request into frame_ and raw_frame_ (see
    // CaptureStream::Capture()). With `strobe` the flash, already lit, strobes
    // for it.
    ::android::base::Result<int64_t> CaptureImage(const RequestSettings& settings, bool strobe,
                                                  bool still, bool raw, bool raw_only,
                                                  int64_t not_before_ns);
    // Returns all buffers of a request with an error.
    void Fail(PendingRequest& request, device::ErrorCode code);
    // The settings of a request with the regions to meter and focus on that a face
    // gives, if it wants that and has none of its own.
    std::shared_ptr<const Metadata> WithFaceRegions(std::shared_ptr<const Metadata> settings);
    // Adds the faces found last to a result.
    void AddFaceMetadata(const RequestSettings& settings, Metadata* metadata);
    // Adds how the lens captured its last frame to the result.
    void AddLensMetadata(SessionLens& lens, const RequestSettings& settings, Metadata* metadata);
    static void AddPostProcessingMetadata(const CameraDescription& camera,
                                          const ExposureState& exposure,
                                          const RequestSettings& settings, Metadata* metadata);
    // Adds what raw converters need to know about a frame to its result.
    void AddRawMetadata(const ExposureState& exposure, Metadata* metadata) const;
    // Waits until nobody else uses the buffer.
    bool WaitForBuffer(OutputBuffer& output);
    // Whether video stabilisation works. Starts it when it is needed.
    bool CanStabilize();
    // Whether GPU upscaling works. Starts it when it is needed.
    bool CanUpscale();
    // Writes the video and preview outputs stabilised. `region` of the last image
    // is their field of view. Returns those that are done.
    std::set<const OutputBuffer*> WriteStabilized(PendingRequest& request, const Rect& region,
                                                  int64_t timestamp);
    // Writes video and preview outputs on the GPU without stabilisation, for
    // frames that have to be upscaled. Returns those that are done.
    std::set<const OutputBuffer*> WriteUpscaled(PendingRequest& request, const Rect& region);
    // Writes one output; false if the buffer has to be returned with an error.
    bool WriteOutput(OutputBuffer& output, const I420Image& image, const Rect& region,
                     const Metadata& settings, bool bokeh_still = false,
                     const RequestSettings* parsed = nullptr);
    void EnsureBokehLens();
    bool ApplyBokehToImage(const I420Image& main_image, const Rect& region, Size target_size,
                           const RequestSettings& parsed, I420Image* out);
    device::StreamBuffer ReturnBuffer(OutputBuffer& output, bool ok);
    void SendResult(device::CaptureResult result, const Metadata* metadata);
    void Notify(const std::vector<device::NotifyMsg>& messages);

    const std::string name_;
    const std::shared_ptr<const CameraDescription> description_;
    const std::shared_ptr<device::ICameraDeviceCallback> callback_;
    const std::shared_ptr<GraphicBuffers> buffers_;
    // May be null.
    const std::shared_ptr<Flash> flash_;
    const DeviceOpeners open_;
    const std::shared_ptr<PipelineAllocator> pipelines_;
    std::unique_ptr<MetadataQueue> request_queue_;
    std::unique_ptr<MetadataQueue> result_queue_;

    // Everything below that is shared between binder threads and the worker.
    std::mutex lock_;
    std::condition_variable changed_;
    bool closed_ = false;
    bool stopping_ = false;
    bool flushing_ = false;
    bool busy_ = false;
    std::deque<PendingRequest> queue_;
    std::map<int32_t, OutputStream> streams_;
    // What the session can do if it is a high speed one, one entry per frame
    // rate, ascending; only changes while the worker is idle.
    std::vector<HighSpeedOutput> high_speed_;
    // Imported buffers by stream ID and buffer ID.
    std::map<int32_t, std::map<int64_t, buffer_handle_t>> buffer_cache_;
    // Settings of the last request, used when a request has none.
    std::shared_ptr<const Metadata> last_settings_;

    // Only used by the worker thread (and configureStreams(), while the
    // worker is idle).
    std::unique_ptr<SessionLens> lens_;
    // For a logical multi-camera: which one of its lenses that is, how to
    // capture with each, and the one on standby.
    size_t lens_index_ = 0;
    std::vector<SessionLens::Plan> plans_;
    std::unique_ptr<StandbyLens> standby_;
    size_t standby_index_ = 0;
    // No attempt to have a lens on standby before that time (CLOCK_MONOTONIC).
    int64_t standby_after_ns_ = 0;
    // The next request is the first one of the stream configuration.
    bool first_request_ = false;
    // The only lens for the images of the logical camera: that of raw frames, or
    // when there are streams of single lenses.
    std::optional<size_t> pinned_lens_;
    // The other lens with streams of its own.
    std::optional<size_t> partner_index_;
    std::unique_ptr<SessionLens> partner_;
    I420Image partner_frame_;
    // Depth lens for dual-camera bokeh still captures.
    bool bokeh_session_ = false;
    bool bokeh_open_failed_ = false;
    bool bokeh_lens_warm_ = false;
    std::unique_ptr<SessionLens> bokeh_lens_;
    I420Image bokeh_aux_frame_;
    I420Image bokeh_out_frame_;
    bool bokeh_aux_ready_ = false;
    // Frames read out later (CLOCK_MONOTONIC) come after those of the lens used
    // before.
    int64_t takeover_ns_ = 0;
    int64_t last_frame_ns_ = 0;
    // The last image of the lens used before, and which one that was.
    std::optional<ViewSketch> previous_view_;
    size_t previous_index_ = 0;
    // Added to the field of view, as a share of it: goes back to 0.
    ViewShift view_shift_;
    Rect last_region_;
    bool fixed_focus_locked_ = false;
    I420Image frame_;
    I420Image scratch_;
    RawImage raw_frame_;
    JpegContext jpeg_context_;
    JpegWorkspace jpeg_workspace_;
    bool device_lost_ = false;
    // Once a request wants faces.
    std::unique_ptr<FaceDetector> face_detector_;
    PriorityFace priority_face_;
    std::unique_ptr<VideoStabilization> stabilization_;
    bool stabilization_failed_ = false;
    std::unique_ptr<GlWarper> upscaler_;
    bool upscaler_failed_ = false;
    // Buffers it has drawn to may be gone.
    bool buffers_changed_ = false;
    // For outputs the GPU can not draw to.
    std::vector<I420Image> stabilized_;
    FlashControl flash_control_;
    bool flash_lit_ = false;
    // When it was lit or turned off (CLOCK_MONOTONIC).
    int64_t flash_changed_ns_ = 0;
    // The scene without the flash and at torch brightness, for the strobe.
    std::optional<Measurement> unlit_;
    std::optional<Measurement> lit_;

    // Serializes results written to result_queue_ and sent to the framework.
    std::mutex result_lock_;

    std::thread worker_;
};

}  // namespace aidl::android::hardware::camera::mainline
