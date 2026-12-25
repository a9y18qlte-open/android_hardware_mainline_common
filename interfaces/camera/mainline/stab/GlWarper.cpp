/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "MainlineCamera_Warp"

#include "stab/GlWarper.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>

#include <GLES2/gl2ext.h>
#include <drm_fourcc.h>
#include <fcntl.h>
#include <libyuv.h>
#include <linux/dma-buf.h>
#include <linux/dma-heap.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <deque>
#include <optional>
#include <string>
#include <tuple>

#include <android-base/logging.h>
#include <android-base/unique_fd.h>

namespace aidl::android::hardware::camera::mainline {

namespace {

using ::android::base::unique_fd;

constexpr const char* kHeap = "/dev/dma_heap/system";

// What GPUs want of images without tiling.
constexpr int32_t kStrideAlignment = 128;
constexpr int32_t kOffsetAlignment = 4096;

// Targets that are kept: the buffers of a few streams.
constexpr size_t kMaxTargets = 48;

constexpr GLuint64 kFenceTimeoutNs = 1'000'000'000;

// From this many pixels of the image per pixel of the output on, single samples
// would leave out some.
constexpr double kShrink = 1.4;

constexpr char kVertexShader[] = R"(#version 300 es
layout(location = 0) in vec2 to;
layout(location = 1) in vec2 from;
out highp vec2 position;
void main() {
    gl_Position = vec4(to * 2.0 - 1.0, 0.0, 1.0);
    position = from;
})";

constexpr char kPlainShader[] = R"(#version 300 es
precision highp float;
uniform mediump sampler2D image;
uniform bool swapped;
in vec2 position;
out mediump vec4 color;
void main() {
    mediump vec4 value = texture(image, position);
    color = swapped ? value.grba : value;
})";

// The mean of an output pixel's share of the image.
constexpr char kShrinkShader[] = R"(#version 300 es
precision highp float;
uniform mediump sampler2D image;
uniform bool swapped;
in vec2 position;
out mediump vec4 color;
void main() {
    vec2 right = dFdx(position) * 0.25;
    vec2 down = dFdy(position) * 0.25;
    mediump vec4 value = (texture(image, position - right - down) +
                          texture(image, position + right - down) +
                          texture(image, position - right + down) +
                          texture(image, position + right + down)) * 0.25;
    color = swapped ? value.grba : value;
})";

// Catmull-Rom interpolation, without the corners, which hardly count: unlike
// the bilinear one it keeps the sharpness, wherever between the pixels a
// position is.
constexpr char kSharpShader[] = R"(#version 300 es
precision highp float;
uniform mediump sampler2D image;
in vec2 position;
out mediump vec4 color;
void main() {
    vec2 size = vec2(textureSize(image, 0));
    vec2 pixel = position * size;
    vec2 center = floor(pixel - 0.5) + 0.5;
    vec2 f = pixel - center;
    vec2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
    vec2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
    vec2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
    vec2 w3 = f * f * (-0.5 + 0.5 * f);
    vec2 w12 = w1 + w2;
    vec2 p0 = (center - 1.0) / size;
    vec2 p12 = (center + w2 / w12) / size;
    vec2 p3 = (center + 2.0) / size;
    vec3 sum = vec3(texture(image, p12).r, 1.0, 0.0) * (w12.x * w12.y);
    sum += vec3(texture(image, vec2(p12.x, p0.y)).r, 1.0, 0.0) * (w12.x * w0.y);
    sum += vec3(texture(image, vec2(p0.x, p12.y)).r, 1.0, 0.0) * (w0.x * w12.y);
    sum += vec3(texture(image, vec2(p3.x, p12.y)).r, 1.0, 0.0) * (w3.x * w12.y);
    sum += vec3(texture(image, vec2(p12.x, p3.y)).r, 1.0, 0.0) * (w12.x * w3.y);
    color = vec4(sum.r / sum.g, 0.0, 0.0, 1.0);
})";

int32_t Align(int32_t value, int32_t to) {
    return (value + to - 1) / to * to;
}

// Memory for an NV12 image that both the CPU and the GPU use.
class Memory {
  public:
    static std::unique_ptr<Memory> Allocate(Size size) {
        std::unique_ptr<Memory> memory(new Memory);
        DmaBufYuv& image = memory->image_;
        image.size = size;
        image.y_stride = image.c_stride = Align(size.width, kStrideAlignment);
        image.c_offset = Align(image.y_stride * size.height, kOffsetAlignment);
        memory->length_ = static_cast<size_t>(
                Align(image.c_offset + image.c_stride * ((size.height + 1) / 2), kOffsetAlignment));
        const unique_fd heap(open(kHeap, O_RDONLY | O_CLOEXEC));
        dma_heap_allocation_data request = {};
        request.len = memory->length_;
        request.fd_flags = O_RDWR | O_CLOEXEC;
        if (heap.get() < 0 || ioctl(heap.get(), DMA_HEAP_IOCTL_ALLOC, &request) != 0) {
            PLOG(ERROR) << kHeap;
            return nullptr;
        }
        memory->fd_.reset(static_cast<int>(request.fd));
        image.fd = memory->fd_.get();
        void* data = mmap(nullptr, memory->length_, PROT_READ | PROT_WRITE, MAP_SHARED, image.fd, 0);
        if (data == MAP_FAILED) {
            PLOG(ERROR) << "mmap";
            return nullptr;
        }
        memory->data_ = static_cast<uint8_t*>(data);
        return memory;
    }
    ~Memory() {
        if (data_ != nullptr) munmap(data_, length_);
    }

    const DmaBufYuv& image() const { return image_; }

    void Write(const I420Image& source) {
        Sync(DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE);
        libyuv::I420ToNV12(source.y(), source.y_stride(), source.u(), source.uv_stride(),
                           source.v(), source.uv_stride(), data_, image_.y_stride,
                           data_ + image_.c_offset, image_.c_stride, source.width(),
                           source.height());
        Sync(DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE);
    }

    void Read(I420Image* target) {
        Sync(DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ);
        libyuv::NV12ToI420(data_, image_.y_stride, data_ + image_.c_offset, image_.c_stride,
                           target->y(), target->y_stride(), target->u(), target->uv_stride(),
                           target->v(), target->uv_stride(), target->width(), target->height());
        Sync(DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ);
    }

  private:
    Memory() = default;

    void Sync(uint64_t flags) {
        dma_buf_sync sync = {.flags = flags};
        if (ioctl(image_.fd, DMA_BUF_IOCTL_SYNC, &sync) != 0) PLOG(WARNING) << "dma-buf sync";
    }

    unique_fd fd_;
    size_t length_ = 0;
    uint8_t* data_ = nullptr;
    DmaBufYuv image_;
};

// The two planes of an image, as textures and to draw to.
struct Surface {
    std::array<GLuint, 2> textures = {};
    std::array<GLuint, 2> framebuffers = {};
    std::array<EGLImageKHR, 2> images = {EGL_NO_IMAGE_KHR, EGL_NO_IMAGE_KHR};
};

Size PlaneSize(Size image, int plane) {
    return plane == 0 ? image : Size{(image.width + 1) / 2, (image.height + 1) / 2};
}

class Warper : public GlWarper {
  public:
    ~Warper() override {
        if (context_ == EGL_NO_CONTEXT) return;
        ReleaseTargets();
        for (Source& source : sources_) {
            Wait(&source);
            Destroy(&source.surface);
        }
        Destroy(&result_);
        eglMakeCurrent(display_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        // With all that is left in it.
        eglDestroyContext(display_, context_);
        eglReleaseThread();
    }

    bool Initialize() {
        display_ = eglGetDisplay(EGL_DEFAULT_DISPLAY);
        if (display_ == EGL_NO_DISPLAY || !eglInitialize(display_, nullptr, nullptr)) {
            LOG(ERROR) << "no EGL: " << std::hex << eglGetError();
            return false;
        }
        const char* extensions = eglQueryString(display_, EGL_EXTENSIONS);
        if (extensions == nullptr ||
            strstr(extensions, "EGL_KHR_surfaceless_context") == nullptr) {
            LOG(ERROR) << "EGL needs surfaces";
            return false;
        }
        create_image_ = reinterpret_cast<PFNEGLCREATEIMAGEKHRPROC>(
                eglGetProcAddress("eglCreateImageKHR"));
        destroy_image_ = reinterpret_cast<PFNEGLDESTROYIMAGEKHRPROC>(
                eglGetProcAddress("eglDestroyImageKHR"));
        target_texture_ = reinterpret_cast<PFNGLEGLIMAGETARGETTEXTURE2DOESPROC>(
                eglGetProcAddress("glEGLImageTargetTexture2DOES"));
        if (strstr(extensions, "EGL_ANDROID_native_fence_sync") != nullptr) {
            create_sync_ = reinterpret_cast<PFNEGLCREATESYNCKHRPROC>(
                    eglGetProcAddress("eglCreateSyncKHR"));
            destroy_sync_ = reinterpret_cast<PFNEGLDESTROYSYNCKHRPROC>(
                    eglGetProcAddress("eglDestroySyncKHR"));
            dup_fence_ = reinterpret_cast<PFNEGLDUPNATIVEFENCEFDANDROIDPROC>(
                    eglGetProcAddress("eglDupNativeFenceFDANDROID"));
        }
        const EGLint config_attributes[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE,
                                            EGL_OPENGL_ES3_BIT_KHR, EGL_NONE};
        const EGLint context_attributes[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
        EGLConfig config;
        EGLint configs = 0;
        eglBindAPI(EGL_OPENGL_ES_API);
        if (create_image_ == nullptr || destroy_image_ == nullptr || target_texture_ == nullptr ||
            !eglChooseConfig(display_, config_attributes, &config, 1, &configs) || configs < 1) {
            LOG(ERROR) << "no usable EGL";
            return false;
        }
        context_ = eglCreateContext(display_, config, EGL_NO_CONTEXT, context_attributes);
        if (context_ == EGL_NO_CONTEXT ||
            !eglMakeCurrent(display_, EGL_NO_SURFACE, EGL_NO_SURFACE, context_)) {
            LOG(ERROR) << "no GL context: " << std::hex << eglGetError();
            return false;
        }

        plain_ = Build(kPlainShader);
        shrink_ = Build(kShrinkShader);
        sharp_ = Build(kSharpShader);
        if (plain_ == 0 || shrink_ == 0 || sharp_ == 0) return false;

        std::vector<uint16_t> indices;
        for (int row = 0; row < WarpMesh::kRows; ++row) {
            for (int column = 0; column < WarpMesh::kColumns; ++column) {
                const int first = row * (WarpMesh::kColumns + 1) + column;
                const int below = first + WarpMesh::kColumns + 1;
                for (const int index : {first, first + 1, below, first + 1, below + 1, below}) {
                    indices.push_back(static_cast<uint16_t>(index));
                }
            }
        }
        indices_ = static_cast<GLsizei>(indices.size());
        std::array<GLuint, 2> buffers;
        glGenBuffers(2, buffers.data());
        vertices_ = buffers[0];
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, buffers[1]);
        glBufferData(GL_ELEMENT_ARRAY_BUFFER,
                     static_cast<GLsizeiptr>(indices.size() * sizeof(uint16_t)), indices.data(),
                     GL_STATIC_DRAW);
        glBindBuffer(GL_ARRAY_BUFFER, vertices_);
        glEnableVertexAttribArray(0);
        glEnableVertexAttribArray(1);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(Vertex),
                              reinterpret_cast<const void*>(offsetof(Vertex, to)));
        glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(Vertex),
                              reinterpret_cast<const void*>(offsetof(Vertex, from)));
        glDisable(GL_DITHER);
        LOG(INFO) << "video stabilisation with " << glGetString(GL_RENDERER) << ", "
                  << glGetString(GL_VERSION);
        return NoError("setup");
    }

    bool SetImage(const I420Image& image) override {
        if (image.width() < 2 || image.height() < 2) return false;
        current_ = (current_ + 1) % sources_.size();
        Source& source = sources_[current_];
        if (!Wait(&source)) return false;
        if (source.memory == nullptr || source.memory->image().size != image.size()) {
            Destroy(&source.surface);
            source.memory.reset();
            GLint largest = 0;
            glGetIntegerv(GL_MAX_TEXTURE_SIZE, &largest);
            if (image.width() > largest || image.height() > largest) return false;
            source.memory = Memory::Allocate(image.size());
            if (source.memory == nullptr ||
                !Import(source.memory->image(), /*target=*/false, &source.surface)) {
                source.memory.reset();
                return false;
            }
        }
        source.memory->Write(image);
        return true;
    }

    bool Draw(const WarpMesh& mesh, const DmaBufYuv& target) override {
        const Surface* surface = Target(target);
        return surface != nullptr && DrawTo(mesh, *surface, target.size, target.cr_first);
    }

    bool Draw(const WarpMesh& mesh, Size size, I420Image* target) override {
        if (result_memory_ == nullptr || result_memory_->image().size != size) {
            Destroy(&result_);
            result_memory_ = Memory::Allocate(size);
            if (result_memory_ == nullptr ||
                !Import(result_memory_->image(), /*target=*/true, &result_)) {
                result_memory_.reset();
                return false;
            }
        }
        if (!DrawTo(mesh, result_, size, /*swapped=*/false) || !Finish(nullptr)) return false;
        target->Resize(size.width, size.height);
        result_memory_->Read(target);
        return true;
    }

    bool Finish(unique_fd* fence) override {
        Source& source = sources_[current_];
        if (source.used != nullptr) glDeleteSync(source.used);
        source.used = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        if (fence != nullptr) *fence = NativeFence();
        if ((fence == nullptr || fence->get() < 0) && !Wait(&source)) return false;
        return NoError("drawing");
    }

    void ReleaseTargets() override {
        for (auto& [key, surface] : targets_) Destroy(&surface);
        targets_.clear();
    }

  private:
    struct Vertex {
        WarpMesh::Point to;
        WarpMesh::Point from;
    };
    // The inode of a dma-buf is its own as long as it exists, and it does while it
    // is a target.
    using TargetKey = std::tuple<dev_t, ino_t, int32_t, int32_t, int32_t, int32_t, int32_t, int32_t>;

    // An image to draw from.
    struct Source {
        std::unique_ptr<Memory> memory;
        Surface surface;
        // Signals when the GPU no longer needs it.
        GLsync used = nullptr;
    };

    static bool Wait(Source* source) {
        if (source->used == nullptr) return true;
        const GLenum status =
                glClientWaitSync(source->used, GL_SYNC_FLUSH_COMMANDS_BIT, kFenceTimeoutNs);
        glDeleteSync(source->used);
        source->used = nullptr;
        if (status != GL_TIMEOUT_EXPIRED && status != GL_WAIT_FAILED) return true;
        LOG(ERROR) << "the GPU does not finish";
        return false;
    }

    // One for all that has been drawn, or none.
    unique_fd NativeFence() {
        if (create_sync_ == nullptr || destroy_sync_ == nullptr || dup_fence_ == nullptr) return {};
        const EGLSyncKHR sync = create_sync_(display_, EGL_SYNC_NATIVE_FENCE_ANDROID, nullptr);
        if (sync == EGL_NO_SYNC_KHR) return {};
        glFlush();
        unique_fd fence(dup_fence_(display_, sync));
        destroy_sync_(display_, sync);
        return fence;
    }

    static bool NoError(const char* what) {
        const GLenum error = glGetError();
        if (error != GL_NO_ERROR) LOG(ERROR) << what << ": GL error " << std::hex << error;
        return error == GL_NO_ERROR;
    }

    static GLuint Build(const char* fragment_shader) {
        const GLuint program = glCreateProgram();
        for (const auto& [type, source] :
             {std::pair(GL_VERTEX_SHADER, kVertexShader),
              std::pair(GL_FRAGMENT_SHADER, fragment_shader)}) {
            const GLuint shader = glCreateShader(type);
            const char* text = source;
            glShaderSource(shader, 1, &text, nullptr);
            glCompileShader(shader);
            glAttachShader(program, shader);
            glDeleteShader(shader);
        }
        glLinkProgram(program);
        GLint linked = GL_FALSE;
        glGetProgramiv(program, GL_LINK_STATUS, &linked);
        if (linked != GL_TRUE) {
            char log[512] = {};
            glGetProgramInfoLog(program, sizeof(log), nullptr, log);
            LOG(ERROR) << "shader: " << log;
            return 0;
        }
        return program;
    }

    bool Import(const DmaBufYuv& image, bool target, Surface* surface) {
        glGenTextures(2, surface->textures.data());
        if (target) glGenFramebuffers(2, surface->framebuffers.data());
        for (int plane = 0; plane < 2; ++plane) {
            const Size size = PlaneSize(image.size, plane);
            std::vector<EGLint> attributes = {
                    EGL_WIDTH, size.width, EGL_HEIGHT, size.height, EGL_LINUX_DRM_FOURCC_EXT,
                    static_cast<EGLint>(plane == 0 ? DRM_FORMAT_R8 : DRM_FORMAT_GR88),
                    EGL_DMA_BUF_PLANE0_FD_EXT, image.fd, EGL_DMA_BUF_PLANE0_OFFSET_EXT,
                    plane == 0 ? image.y_offset : image.c_offset, EGL_DMA_BUF_PLANE0_PITCH_EXT,
                    plane == 0 ? image.y_stride : image.c_stride};
            // libEGL does not tell about EGL_EXT_image_dma_buf_import(_modifiers),
            // which it passes on to the driver.
            const size_t without_modifier = attributes.size();
            if (modifiers_) {
                attributes.insert(attributes.end(),
                                  {EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, DRM_FORMAT_MOD_LINEAR,
                                   EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT, DRM_FORMAT_MOD_LINEAR});
            }
            attributes.push_back(EGL_NONE);
            surface->images[plane] = create_image_(display_, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT,
                                                   nullptr, attributes.data());
            if (surface->images[plane] == EGL_NO_IMAGE_KHR && modifiers_) {
                attributes.resize(without_modifier);
                attributes.push_back(EGL_NONE);
                surface->images[plane] = create_image_(display_, EGL_NO_CONTEXT,
                                                       EGL_LINUX_DMA_BUF_EXT, nullptr,
                                                       attributes.data());
                modifiers_ = surface->images[plane] == EGL_NO_IMAGE_KHR;
            }
            if (surface->images[plane] == EGL_NO_IMAGE_KHR) {
                LOG(ERROR) << "the GPU does not take a buffer of " << image.size.width << "x"
                           << image.size.height << ", stride " << image.y_stride << ": " << std::hex
                           << eglGetError();
                Destroy(surface);
                return false;
            }
            glBindTexture(GL_TEXTURE_2D, surface->textures[plane]);
            target_texture_(GL_TEXTURE_2D, surface->images[plane]);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            if (!target) continue;
            glBindFramebuffer(GL_FRAMEBUFFER, surface->framebuffers[plane]);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                                   surface->textures[plane], 0);
            if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
                LOG(ERROR) << "the GPU does not draw to a buffer of " << image.size.width << "x"
                           << image.size.height;
                Destroy(surface);
                return false;
            }
        }
        if (NoError("import")) return true;
        Destroy(surface);
        return false;
    }

    void Destroy(Surface* surface) {
        glDeleteFramebuffers(2, surface->framebuffers.data());
        glDeleteTextures(2, surface->textures.data());
        for (const EGLImageKHR image : surface->images) {
            if (image != EGL_NO_IMAGE_KHR) destroy_image_(display_, image);
        }
        *surface = {};
    }

    const Surface* Target(const DmaBufYuv& image) {
        struct stat info = {};
        if (fstat(image.fd, &info) != 0) {
            PLOG(ERROR) << "fstat";
            return nullptr;
        }
        const TargetKey key = {info.st_dev,    info.st_ino,       image.size.width,
                               image.size.height, image.y_offset, image.y_stride,
                               image.c_offset, image.c_stride};
        const auto known = std::find_if(targets_.begin(), targets_.end(),
                                        [&](const auto& target) { return target.first == key; });
        if (known != targets_.end()) return &known->second;
        Surface surface;
        if (!Import(image, /*target=*/true, &surface)) return nullptr;
        if (targets_.size() >= kMaxTargets) {
            Destroy(&targets_.front().second);
            targets_.pop_front();
        }
        targets_.emplace_back(key, surface);
        return &targets_.back().second;
    }

    bool DrawTo(const WarpMesh& mesh, const Surface& target, Size size, bool swapped) {
        const Source& source = sources_[current_];
        if (source.memory == nullptr) return false;
        constexpr int kColumns = WarpMesh::kColumns;
        constexpr int kRows = WarpMesh::kRows;
        std::array<Vertex, (kColumns + 1) * (kRows + 1)> vertices;
        if (mesh.points.size() != vertices.size()) return false;
        for (int row = 0; row <= kRows; ++row) {
            for (int column = 0; column <= kColumns; ++column) {
                vertices[row * (kColumns + 1) + column] = {
                        {static_cast<float>(column) / kColumns, static_cast<float>(row) / kRows},
                        mesh.At(column, row)};
            }
        }
        glBufferData(GL_ARRAY_BUFFER, sizeof(vertices), vertices.data(), GL_STREAM_DRAW);

        const Size image = source.memory->image().size;
        const auto& left = mesh.At(0, kRows / 2);
        const auto& right = mesh.At(kColumns, kRows / 2);
        const double scale = std::hypot((right.x - left.x) * image.width,
                                        (right.y - left.y) * image.height) / size.width;
        for (int plane = 0; plane < 2; ++plane) {
            const GLuint program = scale > kShrink ? shrink_ : plane == 0 ? sharp_ : plain_;
            const Size plane_size = PlaneSize(size, plane);
            glBindFramebuffer(GL_FRAMEBUFFER, target.framebuffers[plane]);
            const GLenum all = GL_COLOR_ATTACHMENT0;
            glInvalidateFramebuffer(GL_FRAMEBUFFER, 1, &all);
            glViewport(0, 0, plane_size.width, plane_size.height);
            glUseProgram(program);
            if (program != sharp_) {
                glUniform1i(glGetUniformLocation(program, "swapped"), plane == 1 && swapped);
            }
            glBindTexture(GL_TEXTURE_2D, source.surface.textures[plane]);
            glDrawElements(GL_TRIANGLES, indices_, GL_UNSIGNED_SHORT, nullptr);
        }
        return true;
    }

    EGLDisplay display_ = EGL_NO_DISPLAY;
    EGLContext context_ = EGL_NO_CONTEXT;
    bool modifiers_ = true;
    PFNEGLCREATEIMAGEKHRPROC create_image_ = nullptr;
    PFNEGLDESTROYIMAGEKHRPROC destroy_image_ = nullptr;
    PFNGLEGLIMAGETARGETTEXTURE2DOESPROC target_texture_ = nullptr;
    PFNEGLCREATESYNCKHRPROC create_sync_ = nullptr;
    PFNEGLDESTROYSYNCKHRPROC destroy_sync_ = nullptr;
    PFNEGLDUPNATIVEFENCEFDANDROIDPROC dup_fence_ = nullptr;
    GLuint plain_ = 0;
    GLuint shrink_ = 0;
    GLuint sharp_ = 0;
    GLuint vertices_ = 0;
    GLsizei indices_ = 0;
    // The next image can be copied while the GPU still draws the previous ones.
    std::array<Source, 3> sources_;
    size_t current_ = 0;
    std::unique_ptr<Memory> result_memory_;
    Surface result_;
    std::deque<std::pair<TargetKey, Surface>> targets_;
};

}  // namespace

bool GlWarper::IsAvailable() {
    static const bool available = access(kHeap, R_OK) == 0 && Create() != nullptr;
    return available;
}

WarpMesh GlWarper::CropMesh(Size image, const Rect& crop) {
    WarpMesh mesh;
    if (image.width <= 0 || image.height <= 0) return mesh;
    const double x = static_cast<double>(crop.x) / image.width;
    const double y = static_cast<double>(crop.y) / image.height;
    const double width = static_cast<double>(crop.width) / image.width;
    const double height = static_cast<double>(crop.height) / image.height;
    mesh.points.reserve((WarpMesh::kColumns + 1) * (WarpMesh::kRows + 1));
    for (int row = 0; row <= WarpMesh::kRows; ++row) {
        for (int column = 0; column <= WarpMesh::kColumns; ++column) {
            mesh.points.push_back(
                    {static_cast<float>(x + width * column / WarpMesh::kColumns),
                     static_cast<float>(y + height * row / WarpMesh::kRows)});
        }
    }
    return mesh;
}

std::unique_ptr<GlWarper> GlWarper::Create() {
    auto warper = std::make_unique<Warper>();
    if (!warper->Initialize()) return nullptr;
    // Whether it takes the memory shows with the first image.
    I420Image trial;
    trial.Resize(64, 64);
    std::fill_n(trial.y(), 64 * 64 * 3 / 2, 128);
    const WarpMesh mesh = CropMesh({64, 64}, {0, 0, 64, 64});
    I420Image result;
    if (!warper->SetImage(trial) || !warper->Draw(mesh, trial.size(), &result)) return nullptr;
    return warper;
}

}  // namespace aidl::android::hardware::camera::mainline
