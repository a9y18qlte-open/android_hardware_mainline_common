# gralloc_gbm_mesa
This project provides the implements of Android Hardware Graphics Interfaces.

## General
The code is tested on the platform with RK3588 (Mali G610 GPU) and using the libgbm_mesa from Mesa 25.1.4.

We still need to do more things, but it seems that the basic function is fine.

### Components
Provided:

- Allocator AIDL V2 Service
- Mapper Stable-C (IMapper V5) HAL Module
- Gralloc 4 HAL Module
- Library for using gralloc with GBM (Provided by Mesa)

## Usage
Add packages to `PRODUCT_PACKAGES`, and build the code with AOSP.

## Properties

| Property | Meaning |
|----------|---------|
| `vendor.gralloc.device` | The DRM node to allocate on, `/dev/dri/renderD128` by default. Point it at the primary node of the display (`/dev/dri/card0`) when the display and the GPU are separate devices: Mesa then renders on the GPU through kmsro and allocates scanout buffers on the display, so the display can always import them. The allocator drops DRM master after opening the node, so the composer can still take it |
| `vendor.gralloc.scanout_linear` | `true` allocates the buffers for scanout as linear, for a display that is on another device than the allocation and cannot use the modifiers of the GPU |
| `vendor.gralloc.ycbcr_420_888_nv12` | `true` backs `YCbCr_420_888` buffers with semi-planar NV12 in a single linear R8 buffer instead of the default planar I420 layout |
| `vendor.gralloc.ycbcr_p010_linear` | `true` backs `YCBCR_P010` buffers with semi-planar P010 in a single linear R8 buffer, with rows aligned to 256 bytes |

## Handle ABI

`gralloc_handle_t` in this component is version 5 with two file descriptors,
`prime_fd` and `metadata_fd`. Consumers must use this component's
`src/include/drm/gralloc_handle.h` (or otherwise match
`GRALLOC_HANDLE_VERSION` 5 and `GRALLOC_HANDLE_NUM_FDS` 2). AOSP
`external/libdrm`'s `<android/gralloc_handle.h>` still defines version 4 and
one file descriptor, so legacy consumers built against it reject these
handles. In particular, `interfaces/graphics/composer/drmfb-hidl` imports
handles through that older header and does not work with this allocator until
its handle definition is updated. Composer implementations using mapper
metadata, such as `external/drm_hwcomposer-upstream`, are unaffected.
