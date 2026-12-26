/*
 * Copyright (C) 2025  Levi Marvin (LIU, YUANCHEN) <levimarvin@icloud.com>
 *
 * Authors:
 *      Levi Marvin (LIU, YUANCHEN) <levimarvin@icloud.com>
 */

#ifndef _GRALLOC_GBM_MESA_H_
#define _GRALLOC_GBM_MESA_H_

#include <drm/gralloc_handle.h>

#include <mesa/gbm.h>
#include <mesa/gbm_backend_abi.h>

#include <stddef.h>
#include <unistd.h>

#define GRALLOC_SHARED_METADATA_MAGIC 0x474d4d44u /* 'GMMD' */
#define GRALLOC_SHARED_METADATA_VERSION 2u
#define GRALLOC_SHARED_METADATA_MIN_SIZE 4096u

#define GRALLOC_META_VALID_SMPTE2086 (1u << 0)
#define GRALLOC_META_VALID_CTA861_3 (1u << 1)

/*
 * Shared per-buffer metadata page, carried by gralloc_handle_t::metadata_fd.
 * The page is mapped read-write from a sealed memfd by every process.
 * Dataspace and blend mode use atomics. The HDR fields are serialized with a
 * POSIX record lock on the metadata fd, which the kernel releases if a process
 * exits while holding it.
 */
struct gralloc_shared_metadata {
    uint32_t magic;
    uint32_t version;
    uint32_t dataspace;          /* atomic int32_t aidl Dataspace */
    uint32_t blend_mode;         /* atomic int32_t aidl BlendMode */
    uint32_t valid_flags;        /* GRALLOC_META_VALID_* */
    uint32_t smpte2086_bits[10]; /* float bits: rx,ry,gx,gy,bx,by,wx,wy,maxLum,minLum */
    uint32_t cta861_3_bits[2];   /* float bits: maxCll, maxFall */
};

static inline size_t gralloc_shared_metadata_size(void) {
    long ps = sysconf(_SC_PAGESIZE);
    return (ps > (long)GRALLOC_SHARED_METADATA_MIN_SIZE) ? (size_t)ps
                                                         : GRALLOC_SHARED_METADATA_MIN_SIZE;
}

#define GRALLOC_DEFAULT_DEVICE_PROP "vendor.gralloc.device"
#define GRALLOC_DEFAULT_DEVICE_PATH "/dev/dri/renderD128"
// Allocate the buffers for scanout as linear, for a display on another device
#define GRALLOC_SCANOUT_LINEAR_PROP "vendor.gralloc.scanout_linear"
// Back YCbCr_420_888 buffers with semi-planar NV12 instead of planar I420.
#define GRALLOC_YCBCR_420_888_NV12_PROP "vendor.gralloc.ycbcr_420_888_nv12"
// Back YCBCR_P010 buffers with semi-planar P010 in a single linear R8 buffer.
#define GRALLOC_YCBCR_P010_LINEAR_PROP "vendor.gralloc.ycbcr_p010_linear"

#define MAX(A, B) ((A) > (B) ? (A) : (B))
#define ALIGN(A, B) (((A) + (B)-1) & ~((B)-1))
#define IS_ALIGNED(A, B) (ALIGN((A), (B)) == (A))
#define DIV_ROUND_UP(n, d) (((n) + (d)-1) / (d))

typedef struct gralloc_buffer_desc {
    uint32_t width;
    uint32_t height;
    uint32_t android_format;       // Android PixelFormat
    uint32_t android_usage;        // Android usage
    uint32_t android_reserved_size;
    uint32_t gbm_format;       // GBM FourCC format
    uint32_t flags;        // gbm_bo_flags combinations
    uint32_t layer_count;  // Number of layout
} gralloc_buffer_desc_t;

typedef struct bo_data {
	void *map_data;
	int lock_count;
	int locked_for;
} bo_data_t;

/*
 * gralloc_gbm_device_init()
 * Initialize a GBM device (not create), we create the device by using
 * gralloc_gbm_device_create().
 * @return the fd of GBM device
 */
int gralloc_gbm_device_init();

uint32_t gralloc_gm_android_format_to_gbm_format(uint32_t android_format);
bool gralloc_gm_use_ycbcr_420_888_nv12();
bool gralloc_gm_use_ycbcr_p010_linear();
unsigned int gralloc_gm_get_gbm_flags_from_android_usage(int usage, int format);
int gralloc_gm_get_bpp_from_gbm_format(int gbm_format);
int gralloc_gm_get_bytes_per_pixel_from_gbm_format(int gbm_format);
int gralloc_gm_get_bytes_per_pixel_from_android_format(int android_format);
uint32_t gralloc_gm_android_caculate_pixel_stride(uint32_t android_format, uint32_t stride);
/*
 * A BLOB buffer (a JPEG, for example) is as wide as it is large in bytes,
 * which is beyond what a GPU can make as a linear buffer. It is backed by a
 * buffer of this many bytes per row instead, as many rows as needed.
 */
#define GRALLOC_BLOB_ROW_BYTES 4096
/*
 * Set the size of the buffer to create or import for a BLOB of
 * width x height bytes; returns false for any other buffer.
 */
bool gralloc_gm_get_blob_backing_size(uint32_t android_format, uint32_t width, uint32_t height,
                                      uint32_t *backing_width, uint32_t *backing_height);
/*
 * A YCbCr_420_888 buffer is backed by a single R8 buffer. By default it uses
 * the planar I420 layout (a GPU cannot create GBM_FORMAT_YUV420 directly):
 *
 *   Y   offset 0,                          stride S,   height rows
 *   Cb  offset S * height,                 stride S/2, (height + 1) / 2 rows
 *   Cr  offset S * height + S/2 * ((height + 1) / 2) after Cb, stride S/2
 *
 * When vendor.gralloc.ycbcr_420_888_nv12=true it uses the semi-planar NV12
 * layout instead:
 *
 *   Y     offset 0,          stride S, height rows
 *   CbCr  offset S * height, stride S, (height + 1) / 2 rows
 *
 * S is the stride of the backing buffer. Returns false for any other format.
 */
bool gralloc_gm_get_yuv420_backing_size(uint32_t android_format, uint32_t width, uint32_t height,
                                        uint32_t *backing_width, uint32_t *backing_height);
/*
 * When vendor.gralloc.ycbcr_p010_linear=true, a YCBCR_P010 buffer is laid
 * out as semi-planar P010 in a single linear R8 backing buffer, with 16-bit
 * samples stored little-endian in the R8 rows:
 *
 *   Y     offset 0,          stride S, height rows
 *   CbCr  offset S * height, stride S, (height + 1) / 2 rows
 *
 * S is the stride of the backing buffer in bytes and is 2 * width rounded up
 * to 256 bytes. Returns false for any other format or when the property is
 * disabled.
 */
bool gralloc_gm_get_p010_backing_size(uint32_t android_format, uint32_t width, uint32_t height,
                                      uint32_t* backing_width, uint32_t* backing_height);
inline static int gralloc_get_max_texture_2d_size() {
    // Only VirGL has the max size (witdh and height) limit of texture. 
    return UINT32_MAX;
}
/*
 * Create or reuse a GBM device.
 * @return Error code.
 */
int gralloc_gbm_device_create(int fd, struct gbm_device **dev);
bool gralloc_is_format_supported();
bool gralloc_is_desc_support(const struct gralloc_buffer_desc* desc);
int32_t gralloc_allocate(const struct gralloc_buffer_desc *desc, int32_t *out_stride, native_handle_t **out_handle);
struct gbm_bo *gralloc_get_gbm_bo_from_handle(buffer_handle_t handle);
void gralloc_gbm_destroy_user_data(struct gbm_bo *bo, void *data);
static int gralloc_gbm_map(buffer_handle_t handle, int enable_write, void **addr);
static void gralloc_gbm_unmap(struct gbm_bo *bo);
int gralloc_gbm_bo_lock(buffer_handle_t handle, int usage, int /*x*/, int /*y*/, int /*w*/, int /*h*/, void **addr);
int gralloc_gbm_bo_unlock(buffer_handle_t handle);
int gralloc_gbm_bo_lock_ycbcr(buffer_handle_t handle, int usage, int x, int y, int w, int h, struct android_ycbcr *ycbcr);
int gralloc_gbm_bo_lock_async(buffer_handle_t handle, int usage, int x, int y, int w, int h, void **addr, int fence_fd);
int gralloc_gbm_bo_unlock_async(buffer_handle_t handle, int *fence_fd);
int gralloc_gbm_bo_lock_async_ycbcr(buffer_handle_t handle, int usage, int x, int y, int w, int h, struct android_ycbcr *ycbcr, int fence_fd);
int gralloc_gm_buffer_import(buffer_handle_t buffer_handle);
int gralloc_gm_buffer_free(buffer_handle_t handle);

#endif // _GRALLOC_GBM_MESA_H_