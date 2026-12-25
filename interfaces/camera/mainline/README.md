# Mainline camera HAL

`android.hardware.camera.provider` (AIDL V4) HAL for devices running a
mainline Linux kernel. It turns V4L2 video capture devices into Android
cameras: USB (UVC) webcams, USB HDMI capture cards and other V4L2 capture
devices that deliver processed images, on phones, tablets, laptops and
generic x86 devices alike, without per-device configuration.

It registers `ICameraProvider/internal/0` and handles both internal (built-in,
front / back facing) and external (hotpluggable) cameras.

## Status

Verification status, known issues and what is left: `TODO.md`.

| Feature                                   | State |
|-------------------------------------------|-------|
| Discovery and hotplug of capture nodes    | done |
| Camera devices (characteristics, templates, stream combination queries) | done |
| Capture sessions, YUV and RGBA outputs    | done |
| JPEG outputs with EXIF and thumbnail      | done |
| Sensors behind a media controller pipeline (Qualcomm CAMSS, vimc, ...) delivering processed images | done |
| Flash and torch (LED class devices, V4L2 flash sub-devices) | done; full flash current with LED flash class devices |
| Raw Bayer sensors (software ISP)          | done (CPU, tuning files) |
| Face detection (`SIMPLE`)                 | done (CPU) |
| Video stabilisation (gyroscope and GPU)   | done, for cameras with a hardware ISP |

## Packaging

Everything ships in the vendor APEX `com.android.hardware.camera.provider.mainline`
(APEX manifest name `com.android.hardware.camera.provider`):

* `bin/hw/android.hardware.camera.provider-service.mainline`, run as the init
  service `vendor.camera.provider-mainline` (user `cameraserver`, group
  `camera`),
* its init script and VINTF fragment (`ICameraProvider/internal/0`, version 4).

The service runs in the `hal_camera_default` SELinux domain. Besides what
AOSP grants camera HALs (`/dev/video*`), it needs to read its
`vendor.camera.*` properties and list and watch `/dev` (hotplug);
`device/mainline/common/sepolicy/vendor/hal_camera_default.te` has these.

It also reads sysfs where it may: the parent device of a video node, and the
USB vendor / product ID and `removable` attribute of USB cameras. Generic
sysfs can not be labelled narrowly across platforms, so the policy does not
grant this. Without it, capture nodes are grouped by bus_info and card name
instead of by parent device, and the camera hwdb and the built-in USB port
detection do not apply; firmware orientation / rotation (V4L2 controls) and
properties work regardless.

Install only one camera provider HAL: this HAL also handles external cameras,
so it must not be combined with the AOSP external camera provider either.

## Building

With `device/mainline/common`:

```makefile
TARGET_CAMERA_PROVIDER_HAL := mainline
```

which installs the APEX and the camera hwdb (see below), and refuses to be
combined with `TARGET_EXTERNAL_CAMERA_PROVIDER_HAL`. Otherwise:

```makefile
PRODUCT_PACKAGES += com.android.hardware.camera.provider.mainline
```

Soong config variables (namespace `camera_hal_mainline`):

| Variable                       | Type | Purpose |
|--------------------------------|------|---------|
| `run_as_root`                  | bool | Run the service as root, so that no device node permissions are needed (development only) |
| `include_all_permission_xmls`  | bool | Ship the feature XMLs of every kind of camera the HAL can provide: `android.hardware.camera` (back), `.front` and `.external` |

The feature XMLs claim what the device has, not what the HAL can do. Without
`include_all_permission_xmls`, the product installs the ones matching its
cameras itself. With it, a device that lacks a claimed facing makes CameraX
based apps (such as Aperture) wait about 5 s on a cold start, and crash if
switched to video before they are ready. No XML claims autofocus or a capability level above `LIMITED`,
as the HAL does not provide them. AOSP has no feature XML for a flash alone
(`android.hardware.camera.flash-autofocus` claims autofocus as well).

Example:

```makefile
$(call soong_config_set_bool,camera_hal_mainline,run_as_root,true)
$(call soong_config_set_bool,camera_hal_mainline,include_all_permission_xmls,true)
```

## Camera discovery

Cameras come from two places: camera sensors behind media controllers
(`/dev/mediaN`), and plain capture nodes (`/dev/videoN`).

### Sensors behind a media controller

Every entity with the function `MEDIA_ENT_F_CAM_SENSOR` is a camera candidate
(Qualcomm CAMSS, vimc, ...). From its source pad, every path of data links
that are or can be enabled is followed through the pipeline stages (sub-devices
with a `/dev/v4l-subdevN` node) to a video node. A path delivers the formats
the video node offers (`VIDIOC_ENUM_FMT` with the media bus code) for:

* the sensor's processed (YUV / RGB) media bus codes, when no stage converts,
* the processed source codes of the first converting stage
  (`MEDIA_ENT_F_PROC_VIDEO_PIXEL_ENC_CONV` / `_ISP`, e.g. a debayer), when
  one does,

with the sensor's frame sizes and intervals. The sensor's active media-bus
format is tried first. If it is a Bayer format, the other Bayer orders are
ignored so the wrong color filter order is not exposed; remaining non-Bayer
codes are kept, so paths that use another format (for example JPEG still
capture) stay visible. The path with the most formats wins, then the shortest,
then the one with the most links enabled already.
Sensors with raw Bayer data only (e.g. behind Qualcomm CAMSS), and no
converting stage, are captured raw from a path without one, in a format the
[software ISP](#software-isp) reads (8, 10 or 12 bit, MIPI packed or not).
With `software_isp` off they are logged and skipped.

Before streaming, the session enables the path's links (disabling other links
into the same sink pads and out of the same stages), and sets the formats from the sensor through every
stage: each stage's sink gets what the previous stage sends, its source the
same (or the converted code). The sensor sets the frame interval and carries
the camera controls (AE / AWB lock, firmware orientation and rotation).
Sensors of one media device share its stages. [Two of them](#concurrent-cameras)
can be open at a time when each gets a path of its own.

A sensor wired to a camera interface is built in: such cameras are internal
unless a property or the firmware orientation says otherwise.

### Concurrent cameras

For every sensor, discovery looks for a second path that shares no stage with the
first one (nor with its [hardware ISP](#hardware-isp) paths), except stages that
all paths of the sensor go through, like its CSI receiver. It prefers one that ends
in another hardware block, and gives all sensors of the media device the same two
sets of stages. On Qualcomm CAMSS these are a CSID, two ISPIF lines and a VFE
each, so two cameras can each have raw frames and images of the hardware ISP.

A camera that opens takes the first of its paths that no open camera is in the way
of; if there is none it fails with `MAX_CAMERAS_IN_USE`. The framework is told
beforehand: cameras with a second path cost half of what can be open, the others
all of it, and sensors that can not stream together (two on one CSI receiver)
are listed as conflicting devices.

`getConcurrentCameraIds()` returns the pairs of cameras that go together, with up
to two streams up to 1920x1440 each and a JPEG stream of any size. The product
declares the feature `android.hardware.camera.concurrent` itself.

### Logical multi-camera

With `logical.lenses`, cameras with different fields of view also make up one
camera that changes between them with the zoom ratio. It gets the next free ID, so
that the others keep theirs, or with `logical.replaces_main` that of its main
camera; the main camera itself is then not listed, and has a new ID that only
serves as physical camera ID.

It has the characteristics of its main camera, and a zoom range from the field of
view of the widest lens to the digital zoom of the narrowest one. For every request:

* The narrowest lens that sees all of the field of view is used, and reported as
  `LOGICAL_MULTI_CAMERA_ACTIVE_PHYSICAL_ID`. Images larger than its own are
  enlarged.
* The lens that would be next streams as well, on standby: only its raw frames are
  measured, to keep exposure, white balance and focus up to date for the part of
  the scene that is shown. When it has to take over, it does so with its next frame.
  Until it is ready, e.g. because it had to be opened first, the current lens zooms
  digitally.
* Auto exposure meters the field of view that is shown, unless the app has set a
  region, so that the lenses agree about it.
* Lenses do not look in exactly the same direction. When one takes over, its first
  image is compared to the last one before, and the difference disappears over some
  frames. The HAL remembers it, and from then on moves the field of view between
  the lenses with the zoom ratio.
* The size of things has to match where lenses take over from each other. The fields
  of view tell it for lenses without distortion; `magnification` in the tuning file
  does for others.
* With a raw stream only the main lens is used.
* Up to two of the lenses can have streams of their own (physical camera streams).
  These show the whole field of view of the lens, captured in parallel, and their
  settings and results are in terms of that lens. The images of the logical camera
  then come from one lens only: the main one, if it is among them or there is just
  one, the wider one otherwise.

Next to another open camera only one lens can stream. A camera that opens gets
the path of the lens on standby, and the main lens is used if the current one is in
its way.

### Plain capture nodes

Every `/dev/videoN` node is opened and classified:

* Nodes without video capture, memory to memory devices (codecs), output
  devices and nodes without streaming I/O are ignored. UVC metadata nodes
  are ignored this way.
* Nodes whose input has to be configured through the media controller
  (`V4L2_CAP_IO_MC`) are left to their media device (see above).
* Of the remaining nodes, those offering at least one pixel format the HAL can
  convert become cameras: packed and planar YUV, RGB, grey and MJPEG / JPEG.
  Nodes with raw Bayer formats only go through the
  [software ISP](#software-isp) (or are skipped with `software_isp` off).
* All capture nodes of one device (same parent in sysfs, e.g. the USB
  interface of a UVC camera, or same bus_info and card name when sysfs is not
  readable) form one camera; the lowest numbered node is used.

`/dev` is watched with inotify, so cameras can come and go at any time. Nodes
that can not be opened yet because ueventd has not applied their permissions
are retried. The HAL starts fine without any camera.

### Camera IDs

Internal cameras get the IDs `0`, `1`, ..., external cameras IDs from
`external_id_offset` (default `100`) on. IDs are handed out in a stable order
(by the sysfs path of the device), not in probe order. A camera that is
replugged into the same port gets its previous ID back as long as no other
camera took it.

The framework reads the list of internal cameras once, when the provider
registers. Set `wait_internal_count` if some internal camera probes late.

### Internal and external cameras

An internal camera is listed at boot, faces front or back and reports the
hardware level `LIMITED`; an external one is announced when it appears, faces
"external" and reports the hardware level `EXTERNAL`. When both back and front
internal cameras are present, the first back camera gets ID 0 and the first
front camera gets ID 1, followed by any remaining back and front cameras.

Where a camera is, is decided from the most to the least authoritative
source:

| | Internal / external | Facing (internal cameras) | Rotation (`SENSOR_ORIENTATION`) |
|---|---|---|---|
| 1 | per-device `internal` property | per-device `facing` property | per-device `rotation` property |
| 2 | firmware: `V4L2_CID_CAMERA_ORIENTATION` (device tree `orientation`, ACPI `_PLD`) front / back = internal, external = external | firmware: `V4L2_CID_CAMERA_ORIENTATION` | firmware: `V4L2_CID_CAMERA_SENSOR_ROTATION` (device tree `rotation`), converted to Android's clockwise angle |
| 3 | camera sensor behind a media controller = internal | camera hwdb `ID_CAMERA_DIRECTION` | 0 |
| 4 | USB port: built in (`removable` = `fixed`, from ACPI or the hub descriptor) = internal, `removable` = external | built-in USB camera: front, like the one above a laptop screen | |
| 5 | `default_internal` (default: external) | with `facing_by_resolution`: of the remaining internal cameras, the one with the smallest resolution faces front | |
| 6 | | back | |

For sensors behind a media controller the firmware controls are read from
the sensor's sub-device.

The log shows the decision and where it came from for every camera.

Infrared cameras (camera hwdb `ID_INFRARED_CAMERA=1`, e.g. for face unlock)
are skipped, unless `include_ir` is set or the camera's `enabled` property is
`true`.

### Camera hwdb

The HAL reads the systemd compatible camera hardware database
(`hwdb.d/70-cameras.hwdb`), which maps USB cameras, by vendor and product ID
and their V4L2 name, to their direction and whether they are infrared
cameras. It is read, later entries winning, from
`/vendor/etc/camera/hwdb.d/*.hwdb`, `/odm/etc/camera/hwdb.d/*.hwdb` and the
legacy locations `/vendor/etc/hwdb.d/70-cameras.hwdb` and
`/odm/etc/hwdb.d/70-cameras.hwdb`. Parsing is done by `libhwdb`
(`hardware/mainline/common/libraries/libhwdb`), with lookup keys built like
systemd's `70-camera.rules`:

```
camera:usb:v<vendor ID>p<product ID>:name:<name attribute>:
```

The module `70-cameras.hwdb` (`vendor/mainline/configs/hwdb.d`, imported from
systemd) installs it to `/vendor/etc/hwdb.d/`.

## Camera characteristics

Everything is derived from what the capture node offers:

* Output sizes are the capture sizes of all usable formats, plus 1920x1440,
  1920x1080, 1280x720, 640x480, 320x240 and 176x144 where they fit into the
  largest one.
  Every output size is offered as `PRIVATE`, `YUV_420_888` and `JPEG`, with the
  shortest frame duration of the capture modes that contain it. An output is
  produced by center cropping a capture frame to its aspect ratio and scaling
  it down.
* When a sensor's largest mode contains 3840x2160, no hardware-ISP-sized or
  processed mode covers it, and the camera has a hardware ISP mode at least
  2560x1440 wide (up to 4096 px) plus GPU scaling (`GlWarper`), 3840x2160 is
  also offered at up to 30 fps. Processed/video sessions route it through that
  hardware ISP mode and upscale on the GPU (using Catmull-Rom on luma, with
  video stabilisation in the same pass when requested), keeping digital zoom on
  the hardware ISP instead of falling back to the CPU ISP. Stills larger than
  that mode still switch to the full sensor mode.
* Raw Bayer sensors with a tuning file that has a black level, a colour matrix
  and white points also offer `RAW16` output in their largest mode, with what
  `DngCreator` needs: colour matrices for daylight, neutral point, noise
  profile (`noise`, nominal by default) and lens shading map. Capturing it
  switches the sensor to that mode.
* A session has at most three processed (`PRIVATE` / `YUV_420_888`) streams and
  one `JPEG` stream, and a `RAW16` one if offered, all fed from one capture
  mode. The mode is picked per session: the fastest up to 30 fps, then the one
  that shows the most of the sensor's field of view (from the sensor's crop
  selection), then the smallest that contains every stream, then uncompressed
  over MJPEG, then native over emulated formats.
* Requests for more than that mode's frame rate switch to one picked the same
  way for the highest rate offered, e.g. a 16:9 mode of the sensor at 60 fps.
  Regions, metering and lens shading follow the part of the scene it shows.
  From 45 fps on, frames wait in more buffers instead of being dropped, only
  about 30 per second are measured (AE, AWB, AF), and zoomed images are cut out
  of those of the hardware ISP.
* Raw Bayer modes that only run faster than 60 fps are for constrained high
  speed sessions (slow motion), which need a hardware ISP: 3840x2160, 1920x1080
  and 1280x720 at every rate from 120 fps, in steps of 30, that a mode
  containing the size has. Each comes as a fixed range for the video and one
  from 30 fps for the preview, which gets 30 frames per second of the same
  sensor mode with the same exposure limit. The batch size is the rate divided
  by 30. Sessions have one or two `PRIVATE` streams of the same size; 3A is
  automatic and post-processing `FAST` whatever the request says.
* AE target fps ranges: a fixed range for every frame rate the device offers,
  plus a variable one from 15 fps up unless that would narrow the field of view.
* Digital zoom up to 8x, center crop only.
* Contrast detection autofocus (`AUTO`, `MACRO`, `CONTINUOUS_PICTURE`,
  `CONTINUOUS_VIDEO` and manual focus distance in `OFF`) when the sensor has
  a lens sub-device linked in the media graph. Passive continuous AF waits for
  AE to settle and uses a multi-frame reference, asymmetric drop detection
  with scene-change gating, a rescan cooldown, and local hill climbing before
  falling back to a bidirectional full sweep on rescans and tap focus; it keeps
  focus across `AUTO`/`MACRO` to continuous mode transitions.
* `MANUAL_POST_PROCESSING` for sensors with exposure controls that offer `RAW16`
  and have a shading table: white balance gains, colour matrix, tone curves, and
  switches for lens shading correction, noise reduction, edge enhancement and
  hot pixel correction (`OFF`, `FAST`, `HIGH_QUALITY`).
  The effects `MONO`, `NEGATIVE`, `SOLARIZE`, `SEPIA`, `POSTERIZE` and `AQUA`
  come with it.
* Scene modes (`CONTROL_MODE_USE_SCENE_MODE`) for raw Bayer sensors: `ACTION`
  (when the sensor has exposure controls; caps AE exposure at 8 ms with extra
  gain headroom), `PORTRAIT` (face-priority AE/AF when face detection is on,
  gentler contrast and saturation), `LANDSCAPE` (infinity focus on focusing
  lenses, higher contrast and saturation), `NIGHT` (allows 15 fps long
  exposure, stronger shadow lift, extra gain headroom and multi-frame still
  merging), `HDR` (-0.5 EV highlight protection, stronger shadow lift and
  multi-frame still merging), `SUNSET` (warm white balance bias, -0.33 EV,
  higher saturation) and `CANDLELIGHT` (warmer white balance bias, -0.25 EV,
  stronger shadow lift). `FACE_PRIORITY` keeps the request's AE/AWB/AF modes;
  the other scene modes override them to automatic (except `LANDSCAPE`, which
  forces `AF_MODE_OFF` at infinity on focusing lenses). `CONTROL_MODE_AUTO` and
  `OFF` ignore the scene mode.
* `SYNC_MAX_LATENCY_PER_FRAME_CONTROL` is advertised on raw Bayer cameras with
  sensor exposure controls: changing manual exposure, sensitivity, frame
  duration, or manual hardware-ISP controls drains the pipeline until the new
  setting has taken effect (leaving steady manual and automatic streaming
  unthrottled). Other cameras report `SYNC_MAX_LATENCY_UNKNOWN`.
* `BURST_CAPTURE`, `ULTRA_HIGH_RESOLUTION_SENSOR` and hardware level `FULL` are
  not advertised: full-size YUV capture on 24 MP IMX576 runs through the CPU ISP
  (~1.7 fps), and offering binned `RAW16` alongside full size would require
  shrinking default `ACTIVE_ARRAY_SIZE` and moving 24 MP outputs behind
  `MAXIMUM_RESOLUTION`.
* Video stabilisation, see [there](#video-stabilisation).
* Dual-camera bokeh (`CONTROL_MODE_USE_EXTENDED_SCENE_MODE` with
  `CONTROL_EXTENDED_SCENE_MODE_BOKEH_STILL_CAPTURE`, max size set to the largest
  binned full-field capture mode and zoom ratio range `[1.0, 1.0]`) when the
  tuning file sets `bokeh_helper`, `bokeh_depth_camera`, `bokeh_cal_path`,
  `bokeh_cal_offset`, `bokeh_cal_size` and `bokeh_fov`, the helper executable
  exists, the depth camera is present, and the calibration blob is readable and
  non-blank. Bokeh still requests capture the depth camera alongside the main
  camera, invoke the helper over anonymous pipes with NV21 frames, and fall back
  to the unblurred still on any error.
* With a flash (see [Flash and torch](#flash-and-torch)): `FLASH_INFO_AVAILABLE`,
  the AE modes `ON_AUTO_FLASH`, `ON_ALWAYS_FLASH` and `ON_AUTO_FLASH_REDEYE`, and
  torch strength levels when the LEDs have more than one.
* V4L2 does not describe optics. By default, focal length, aperture and
  physical sensor size are nominal values of a typical webcam (3.6 mm wide
  sensor, 70 degree horizontal field of view, f/2.0); tuning files can
  override them with `lens`.
* `SENSOR_ORIENTATION` is 0 for external cameras (see above for internal
  ones).
* With `advertise_rgb`, every output size is also offered as `RGBA_8888`.

## Capture sessions

A session streams from the capture node in the mode picked for its stream
configuration and processes one request per captured frame, in order, on its
own thread:

* Every frame is converted to I420 once (packed / planar / semi-planar YUV,
  RGB and grey with libyuv, MJPEG with libyuv's libjpeg based decoder), then
  center cropped to the zoom region and each output's aspect ratio and scaled
  into the output buffers. Frames the driver flags as corrupt or that fail to
  decode are skipped. When several frames are already waiting, only the newest
  is used and the older ones go straight back to the driver.
* `PRIVATE` streams get `YUV_420_888` buffers, or `RGBA_8888` ones with
  `prefer_rgb` unless they feed a video encoder.
* JPEG outputs are encoded with libjpeg(-turbo) from the same frame, in full
  range, with EXIF data (make and model, date, orientation, GPS, focal length,
  aperture, ...) generated by the AOSP camera helper library and a thumbnail
  of the requested size. The JPEG orientation is stored in EXIF; the pixels are
  not rotated. Images of 4 MP and more are encoded in strips by all cores
  and joined with restart markers.
* The frame interval follows the upper end of the AE target fps range; a
  fixed range also turns off the device's `exposure_auto_priority`, so that
  auto exposure keeps the frame rate. Changing the frame interval restarts
  streaming.
* AE and AWB locks use `V4L2_CID_3A_LOCK`, or freeze the automatic exposure /
  white balance by switching to manual mode with the current value. Power
  line frequency (antibanding) is set to automatic where the device offers it.
  AE and AWB report `SEARCHING` until the software ISP's algorithms are done;
  other cameras always claim to have converged. A precapture trigger reports
  `PRECAPTURE` until the exposure settled, 1.5 s at most; with a flash see
  below.
* The `BLACK` and `SOLID_COLOR` test patterns output black frames, JPEGs
  included (camera privacy mode); `SOLID_COLOR` ignores the requested color.
* Timestamps are the driver's frame timestamps converted to
  `CLOCK_BOOTTIME`.
* A device that disappears while streaming ends the session with
  `ERROR_DEVICE`.

## Software ISP

Raw Bayer capture modes are processed on the CPU, in bands of rows spread
over all cores:

1. Black level, lens shading correction, white balance and digital gain on
   the linear samples.
2. Same-colour 3x3 hot pixel / dead pixel rejection when `HOT_PIXEL_MODE` is
   `FAST` or `HIGH_QUALITY` (NEON-accelerated; off in `OFF`), followed by
   Malvar-He-Cutler demosaicing, or one RGB pixel per 2x2 block at half or
   two thirds of the resolution when every output fits (see below).
3. Colour correction matrix, then a tone curve (sRGB gamma with optional
   contrast).
4. RGB to I420 (BT.601, limited range), with luma sharpening and chroma
   denoising.

Without a tuning file there is no lens shading or colour correction (25%
extra saturation makes up for the latter), and no sharpening or denoising;
the black level defaults to 16 at 8 bit, i.e. 64 at 10 bit, as on most
sensors. A tuning file (per-device `tuning`) sets all of these for a camera
module, one `key values...` line each, `#` comments:

| Key | Values | Meaning |
|-----|--------|---------|
| `black_level` | n | In the sensor's bit depth; the per-device `black_level` overrides it. |
| `gain_model` | `linear` / `sony <base>` | How the analogue gain control maps to a factor: value / minimum, or base / (base - value) (Sony, value 0 is 1x). |
| `ccm` | 9 numbers | Colour correction matrix, row major, on white balanced linear RGB. |
| `lsc_grid` | columns rows | Size of the lens shading grids, spanning the frame. |
| `lsc_r`, `lsc_gr`, `lsc_gb`, `lsc_b` | columns x rows numbers | Lens shading gains per Bayer colour. |
| `lsc_luma` | 0-1 | Share of the luminance shading corrected; colour shading is corrected fully. |
| `saturation` | n | Chroma gain. |
| `contrast` | n | Contrast of the tone curve, 0 is plain sRGB. |
| `sharpen` | amount [threshold] | Luma unsharp mask; differences below the threshold (8 bit levels) are left alone. |
| `chroma_denoise` | radius | Chroma box filter radius in chroma samples. |
| `af_range` | infinity macro | Lens positions (`V4L2_CID_FOCUS_ABSOLUTE`) of focus at infinity and the closest focus. |
| `af_settle` | milliseconds | Time the lens takes to settle after a move (default 15). |
| `flash_ratio` | factor | Light of the flash at its flash current, relative to that at torch brightness (default 4). |
| `gyro_offset` | milliseconds | Lets the camera [stabilise video](#video-stabilisation): what to add to the time at which a frame was read out for the gyroscope's time of the same moment. |
| `lens` | focal_mm aperture hfov_deg | Physical focal length (mm), f-number, and horizontal field of view (degrees) for camera characteristics. |
| `noise` | shot read | Noise of the raw samples, see `NoiseModel` in `isp/IspTuning.h`. |
| `noise_grain` | width height 0-1 | How coarse the noise of the sensor mode of that size is, e.g. 1 for one that is interpolated from groups of pixels of one colour. |
| `magnification` | factor | Size of things in the middle of the image relative to the main lens of a [logical multi-camera](#logical-multi-camera), for lenses whose field of view does not tell it (distortion). |
| `sensitivity` | width height factor | Sensitivity of the sensor mode of that size relative to the others, e.g. of a binned mode that sums pixels. |

Statistics of every frame (mean per colour, clipped samples) drive:

* auto white balance: gray world, smoothed;
* auto exposure: towards 18% gray, with the sensor's `V4L2_CID_EXPOSURE`
  first, then `V4L2_CID_ANALOGUE_GAIN` (or `V4L2_CID_GAIN`) through the
  gain model up to 8x, then longer frames (`V4L2_CID_VBLANK`) as far as the
  requested frame rate range allows, then the rest of the gain and up to 4x
  digital gain. It waits two frames after each change for it to show.
  Without such controls, only digital gain is used;
* antibanding: exposure times are multiples of half the mains period (50 Hz,
  60 Hz, or `mains_hz` for AUTO) unless the scene is too bright for that.

* shadow lift (`isp/ToneMap.h`): AE keeps bright areas from clipping, which
  leaves a room with a window in view dark. The darker half of the zones tells
  how much gain dark areas need, up to 4x or what noise allows. The lift
  changes smoothly, holds with the AE lock, and is off for manual exposures,
  tone curves of the app and frames lit by the flash. The preview and videos
  get it as part of the tone curve, less of it at low gains, where the 8 bits of
  the hardware ISP would show as bands. `TONEMAP_CURVE` in the results is
  the curve with the lift.

Manual exposures longer than a frame lengthen the frames too, up to 400 ms, and
so does `SENSOR_FRAME_DURATION`. Results report what the frame was exposed with:
sensors take new settings over at the start of a frame, for the exposure of the
next one, so the HAL remembers when it set what (`session/SensorHistory.h`).

AE and AWB locks freeze them.

Requests with the `STILL_CAPTURE` intent and a BLOB output of the full image
take more time for a better one (`SoftIsp::ProcessStill()`):

1. When the gain is 3x or more, or shadows are lifted by 2x or more, up to three
   more frames of the same exposure are averaged with the first one
   (`isp/FrameMerger.h`): aligned in tiles, and only where they show the same.
   Not with a RAW output, a manual exposure, a tone curve of the app, noise
   reduction `OFF`, or for the frame lit by the flash.
2. Shadows are lifted area by area instead of by the tone curve, which keeps
   the contrast within them.
3. Noise is reduced at several scales, by the noise that the model of the
   tuning, the gains and the number of averaged frames predict for each area.

Capture modes are picked as for other cameras. When a configuration has a
still capture (BLOB) stream that needs a larger mode than the other streams,
those run from the smaller mode (usually binned), and requests with a BLOB
output switch to the larger one; the exposure carries over, scaled by the
modes' `sensitivity`. When it is too dark for the larger mode (AE already
uses digital gain, and the larger mode would need more than the maximum),
still captures stay in the smaller mode, processed at full resolution and
scaled up. A mode is processed at half, or else two thirds, of its
resolution when every output it serves, cropped to its aspect ratio, is at
most 35% larger than the processed frame. The limit lets 1080p video come
from half of a 12 MP binned mode: the software ISP can't process two thirds
of it at 30 fps.

### Hardware ISP

On Qualcomm CAMSS with a VFE that can process Bayer data on its PIX line, and
a driver with the controls of `linux/qcom-camss-isp.h`, the sensor's frames go
two ways: raw to the usual video node, and through the VFE, which scales them
and writes NV12 to a video node of its own. The raw frames still give the
timestamps, statistics (AE, AWB) and focus measure; the VFE's images replace
those of the software ISP in the preview mode, in a size (from half the capture
size up) that every output can be cut out of without enlarging it. The software ISP keeps making
still captures, zoomed images cut out of the sensor's full resolution, and
any image the VFE misses. When the VFE can not be set up or stops delivering,
the software ISP takes over.

Black level, white balance and digital gain, lens shading, colour correction,
tone curve and saturation come from the same tuning file. The VFE does no
sharpening, denoising or hot pixel correction, and has one tone curve for all colours: still
captures with `HIGH_QUALITY` noise reduction, edge enhancement or hot pixel correction and requests
with different curves take the software ISP. Scene mode white balance, contrast and saturation biases
apply in both paths. It only sees the upper 8 of the sensor's 10 bits,
which tints dark areas without enough noise to hide the steps, so the HAL
measures the lost bits in the raw frames and corrects the colours with them.

Both capture buffer rings are prepared while the sensor is idle, and the
hardware ISP starts streaming immediately before the raw node so the two streams
start in lockstep; the ISP ring keeps ready frames instead of dropping ahead of
timestamp matching. If a driver returns a single-plane `NV12` `sizeimage`
smaller than the requested frame requires (e.g. a height cap that omits part of
the chroma plane), setup retries once at an aspect-preserving size that fits,
falling back to the software ISP if it still does not fit.

Such a path is found by the black level control of a stage on a branch off the
path of the raw frames. Where the paths can split shows when the links are
enabled: each possible branch is tried, the longest common path first. It is
only used with raw modes up to 4096 pixels
wide. `hardware_isp` off ignores it.

## Face detection

Cameras offer `STATISTICS_FACE_DETECT_MODE_SIMPLE`: rectangles and scores of up
to 10 faces, no IDs or landmarks. Requests that do not ask for it cost nothing.

* The detector is the C core of AOSP's `external/neven`, in `third_party/neven`,
  with its small model built in: there is no file to install.
* It gets the part of the frame that the request shows, scaled down to 320 pixels,
  on a low-priority thread of its own. Frames never wait for it; results carry the
  faces found last.
* It finds upright faces only. The image is turned by the sensor orientation
  first, and while there is no face, by the other ways to hold the device in turn.
* Without a face it searches once a second, more often at first. Known faces are
  followed ten times a second in a window around them. A face counts once seen
  twice. This is about 5 % of one CPU at 30 fps on SDM660.
* Faces have to be about 1/20 of the longer side of the image between the eyes, and
  1/29 now and then. Profiles and strongly tilted heads are not found.
* Rectangles are in the active array, or in what `CONTROL_ZOOM_RATIO` makes of it,
  and go on when a logical camera changes its lens. The results of its
  physical cameras have the mode `OFF`.
* `CONTROL_SCENE_MODE_FACE_PRIORITY` lets exposure and focus go by the largest
  face, unless the request has regions of its own.
* High-speed sessions, stills and raw images go without.

### Video stabilisation

`CONTROL_VIDEO_STABILIZATION_MODE_ON` for internal cameras with a hardware ISP,
on devices with a gyroscope, when the tuning file has `lens` and `gyro_offset`:

* The gyroscope (at 200 Hz, through `android.frameworks.sensorservice`) tells the
  orientation of the camera for every row of a frame. A virtual camera that moves
  smoothly stays where it is while the hands only shake, follows the faster the
  further it is off, and goes along with turns. The GPU (OpenGL ES 3, no surface)
  draws what it would have seen, as a grid of 16x24 cells whose rows are turned
  each by themselves. This also removes the skew of a rolling shutter.
* The field of view of the video and preview is 1/1.2 of the one without, in each
  direction and at every zoom ratio. The zoom ratio and crop region of the results do
  not account for it. What is around it is what the image can be moved by, and
  with zoom there is more of it than is used.
* The images wait for the gyroscope, up to 20 ms after the middle of the frame was
  read out: about as long as they take to get there anyway. No frame is held
  back.
* It is a session key: without it the session parameters do not say that larger
  images are needed. It still works then, less sharp.
* JPEGs of such a session show the whole field of view, not stabilised. High speed
  sessions and logical multi-cameras do not offer it.
* The GPU draws to output buffers whose layout is linear NV12 or NV21, which go back
  with a release fence. Others are written by the CPU from a copy.
* When the sensor service, the gyroscope or the GPU does not work, the results
  say `OFF` and the images are those without stabilisation. Whether there is a
  gyroscope is looked up when the camera is found, before the sensor service may be
  up, from the feature file `android.hardware.sensor.gyroscope.xml` in `/vendor` or
  `/odm`.
* Access: the policy has to let the HAL find and call the sensor service (and be
  called back), use the GPU, and allocate from `/dev/dma_heap/system`. AOSP grants
  this to camera HALs, except for `binder_call(hal_camera_default, system_server)` in
  both directions. libEGL also reads `zygote_config_prop`.
* The APEX links `libEGL.so` and `libGLESv3.so` of the system. The build lists them in
  `requireNativeLibs` of its manifest, from which linkerconfig makes them visible, so
  a binary that is replaced on its own in an older APEX does not start.

`gyro_offset` is what is left of the difference between the clocks of the two:
record a scene while shaking the phone and choose the value that leaves the
least motion.

## Flash and torch

A camera's flash is one or more LEDs switched together (e.g. the two LEDs of
a dual tone flash). They come from, in this order:

1. the per-device property `flash_led`: LED class device names, or `none`;
2. V4L2 flash sub-devices linked to the camera's sensor in the media graph
   (an ancillary link, from the sensor's `flash-leds` in the device tree);
3. when neither applies to any camera: every LED class device whose name
   says flash or torch (`white:flash`, `led:torch_0`, ...) goes to the first
   internal back camera.

Mainline flash drivers (`leds-qcom-flash`, `leds-qcom-flash-v1`, ...)
register an LED class device; the HAL sets its `brightness` (levels up to
`max_brightness`). V4L2 flash sub-devices are driven in torch mode with
`V4L2_CID_FLASH_TORCH_INTENSITY` steps as levels; the HAL keeps them open, which
disables the LED's sysfs interface.

* The torch (`setTorchMode()`, strength levels) works while the camera is
  closed, and becomes unavailable (and off) while it is open. Status changes
  are reported to the framework.
* `FLASH_MODE_TORCH` lights the LEDs at full torch brightness while requested,
  `FLASH_MODE_SINGLE` fires the flash for the request's frame. With
  `AE_MODE_ON_ALWAYS_FLASH`, `ON_AUTO_FLASH` and `ON_AUTO_FLASH_REDEYE` still
  captures fire it: always, or when the scene is dark. `AE_STATE` is
  `FLASH_REQUIRED` while it is.
* Dark means that the software ISP's exposure (seconds x ISO) went above
  800/30, until it falls below half of that; for cameras without it, a mean
  luma below 60 of 255.
* A precapture trigger lights the LEDs ahead at torch brightness (pre-flash,
  `AE_STATE_PRECAPTURE` for 500 ms, 1 s against red eyes), so that auto exposure
  adapts; they stay lit up to 3 s waiting for the still capture.
* LED flash class devices with a writable `flash_brightness`, `flash_timeout`
  and `flash_strobe` fire at their full flash current when the camera has a raw
  Bayer sensor:
  * What the flash adds to each zone of the frame is the difference between a
    frame without flash and one of the pre-flash (the HAL makes a short one if
    the app did not), times `flash_ratio` of the tuning file. This gives exposure
    and white balance of the capture, unless the app sets them.
  * The LEDs strobe from when the sensor is set up until the first frame
    that was exposed under them all the time is read out, 1 s at most. The
    preview goes on with the exposure from before the pre-flash.
  * They rest for 1 s after a strobe; captures in that time are lit like the
    ones below.
* Otherwise firing the flash lights the LEDs at full torch brightness and
  captures a frame that was read out at least 150 ms after they came on.
* Device side: the LEDs' sysfs attributes have to be writable by the HAL's
  user (`ueventd.rc`) and labelled for it (SELinux). The `device/mainline/common`
  tree does both for LEDs named `*:flash*` / `*:torch*`.

## Properties

All keys start with `vendor.camera.`. They are read once when the HAL starts;
per-device keys when the device is discovered.

| Key                    | Type | Default | Meaning |
|------------------------|------|---------|---------|
| `default_internal`     | bool | `false` | Treat cameras as internal unless something says otherwise. |
| `wait_internal_count`  | int  | `0`     | Number of internal cameras to wait for before registering the provider (max 64). |
| `wait_internal_ms`     | int  | `10000` | Maximum time to wait for them (max 60000). |
| `external_id_offset`   | int  | `100`   | First camera ID of external cameras. |
| `facing_by_resolution` | bool | `false` | Of the internal cameras whose facing nothing else determines, the one with the smallest resolution faces front, the others back. |
| `include_ir`           | bool | `false` | Also use infrared cameras. |
| `prefer_rgb`           | bool | `false` | Write RGBA 8888 instead of YUV into `PRIVATE` streams that do not feed a video encoder, for GPU consumers that handle YUV buffers badly. |
| `advertise_rgb`        | bool | `false` | Also offer RGBA 8888 output streams. Not a format camera apps expect; some CTS tests fail with it. |
| `software_isp`         | bool | `true`  | Use raw Bayer only cameras through the software ISP; `false` skips them. |
| `hardware_isp`         | bool | `true`  | Let a [hardware ISP](#hardware-isp) make the preview and video images of such cameras. |
| `face_detection`       | bool | `true`  | Offer [face detection](#face-detection). |
| `mains_hz`             | int  | `50`    | Mains frequency (50 or 60) the AUTO antibanding mode assumes. |
| `mbus_jpeg`            | bool | `true`  | Offer the JPEG media bus code of media controller sensors as a capture format; `false` when it is a still capture that cannot stream. |
| `logical.lenses`       | IDs  | unset   | Comma separated IDs of internal cameras that also make up a [logical multi-camera](#logical-multi-camera), the main one first. |
| `logical.replaces_main` | bool | `false` | The logical camera takes the ID of its main camera, which then only exists as part of it. |
| `bokeh.enable`         | bool | `true`  | Set `false` to disable dual-camera bokeh even when configured and available. |
| `bokeh.helper`         | path | unset   | Override `bokeh_helper` from the tuning file (absolute path). |
| `bokeh.cal_path`       | path | unset   | Override `bokeh_cal_path` from the tuning file (resets offset to `0` unless `bokeh.cal_offset` is set). |
| `bokeh.cal_offset`     | int  | unset   | Override `bokeh_cal_offset` from the tuning file (decimal or `0x` hex). |
| `bokeh.blur`           | int  | `70`    | Bokeh blur intensity (0–100). |
| `log.verbose`          | bool | `false` | VERBOSE instead of DEBUG logging. |

### Per-device properties

`vendor.camera.device.<selector>.<key>`, where `<selector>` is any of the
following, most specific first. For every key the most specific selector that
sets it wins.

| Selector       | Example |
|----------------|---------|
| node name      | `video0` |
| bus_info       | `usb-0000:00:14_0-6` |
| USB ID         | `usb:046d:082d` |
| card name      | `HD_Pro_Webcam_C920` |

For a sensor behind a media controller:

| Selector       | Example |
|----------------|---------|
| sensor entity  | `ov5675_2-0036` |
| sensor model   | `ov5675` |

Characters other than `[0-9A-Za-z]`, `:`, `@` and `-` are replaced by `_`,
including dots. The HAL logs the selectors of every camera it finds:

```
adb logcat -s MainlineCamera_Discovery
```

| Key        | Type | Meaning |
|------------|------|---------|
| `enabled`  | bool | `false` ignores the device, `true` uses it even if it is an infrared camera. |
| `internal` | bool | Internal (`true`) or external (`false`) camera. |
| `facing`   | string | `back` (or `rear`) / `front`, for internal cameras. |
| `order`    | int  | Position among the internal cameras of that facing, which decides the camera ID: lower ones first, 0 when unset, then by sensor name. |
| `rotation` | int  | `ANDROID_SENSOR_ORIENTATION` of an internal camera: clockwise rotation (0, 90, 180, 270) that makes the image upright on the display in its natural orientation. |
| `prefer_rgb` | bool | Overrides the global `prefer_rgb`. |
| `advertise_rgb` | bool | Overrides the global `advertise_rgb`. |
| `black_level` | int | Black level of a raw Bayer sensor in its bit depth (e.g. `64` of 1023 at 10 bit), for the software ISP. |
| `tuning` | string | Absolute path of the software ISP's [tuning file](#software-isp) for the camera module. |
| `flash_led` | string | The camera's flash LEDs: comma separated LED class device names (`white:flash,yellow:flash`), or `none`. Setting it on any camera turns off the automatic assignment. |

Example: `setprop vendor.camera.device.usb:046d:082d.internal true`

## Testing

Unit tests (on the device). They cover discovery, the media pipeline, the
request pipeline and the flash against fake devices:

```
atest camera_provider_mainline_test
```

The HAL against the framework's expectations:

```
atest VtsAidlHalCameraProvider_TargetTest
atest CtsCameraTestCases
```

Properties are read when the service starts (per-device ones when a camera
appears); restart it after changing them:

```
adb shell setprop vendor.camera.log.verbose true
adb shell stop vendor.camera.provider-mainline
adb shell start vendor.camera.provider-mainline
adb logcat -s MainlineCamera_Discovery MainlineCamera_Provider MainlineCamera_Session
```

### Without camera hardware

The kernel's test drivers (`CONFIG_V4L_TEST_DRIVERS`) make cameras out of
thin air:

* `vivid` (`CONFIG_VIDEO_VIVID`) creates plain capture nodes, like a USB
  camera without the USB. One webcam-like capture node:

  ```
  adb shell modprobe vivid node_types=0x1 num_inputs=1 input_types=0x0
  ```

  It has no USB port or firmware placement, so it comes up as an external
  camera; `vendor.camera.default_internal` or its per-device `internal`
  property (selector `vivid`, see the discovery log) makes it internal.
* `vimc` (`CONFIG_VIDEO_VIMC`) creates a media controller pipeline like a
  phone's: "Sensor A" and "Sensor B" feed raw Bayer through "Debayer A/B"
  and a "Scaler" to "RGB/YUV Capture", next to "Raw Capture 0/1".

  ```
  adb shell modprobe vimc
  ```

  Both sensors become internal cameras captured through the debayer; the
  raw capture nodes are not used. Only one of them can be open at a time.

Removing the module (`rmmod vivid`) unplugs its cameras, which exercises the
hotplug path.

### Flash without a flash LED

Any LED class device can stand in for a flash: set the `flash_led` property
of an internal camera to its name (`ls /sys/class/leds`), e.g. a keyboard
LED on a laptop or the vivid camera marked internal. Outside the `*:flash*`
/ `*:torch*` names it is not writable by the HAL's user; use `run_as_root`
(and permissive SELinux) for that. The torch tile in quick settings then
drives it, and flash captures light it.
