/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "MainlineCamera_Bokeh"

#include "bokeh/Bokeh.h"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>

#include <android-base/logging.h>
#include <android-base/properties.h>
#include <android-base/unique_fd.h>

#include "convert/FormatConverter.h"

extern char** environ;

namespace aidl::android::hardware::camera::mainline {

namespace {

constexpr int32_t kDefaultBlur = 70;
constexpr uint32_t kMaxCalSize = 65536;
constexpr uint32_t kMaxDim = 4096;

int64_t NowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
            .count();
}

bool WriteAllWithTimeout(int fd, const void* data, size_t len, int64_t deadline_ms) {
    const uint8_t* ptr = static_cast<const uint8_t*>(data);
    size_t sent = 0;
    while (sent < len) {
        const int64_t rem = deadline_ms - NowMs();
        if (rem <= 0) return false;
        pollfd pfd = {fd, POLLOUT, 0};
        const int pr = poll(&pfd, 1, static_cast<int>(rem));
        if (pr < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (pr == 0 || (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) return false;
        const ssize_t n = write(fd, ptr + sent, len - sent);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN) continue;
            return false;
        }
        if (n == 0) return false;
        sent += static_cast<size_t>(n);
    }
    return true;
}

bool ReadAllWithTimeout(int fd, void* data, size_t len, int64_t deadline_ms) {
    uint8_t* ptr = static_cast<uint8_t*>(data);
    size_t got = 0;
    while (got < len) {
        const int64_t rem = deadline_ms - NowMs();
        if (rem <= 0) return false;
        pollfd pfd = {fd, POLLIN, 0};
        const int pr = poll(&pfd, 1, static_cast<int>(rem));
        if (pr < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (pr == 0) return false;
        const ssize_t n = read(fd, ptr + got, len - got);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN) continue;
            return false;
        }
        if (n == 0) return false;
        got += static_cast<size_t>(n);
    }
    return true;
}

void WaitChild(pid_t pid, int64_t deadline_ms) {
    int status = 0;
    while (true) {
        const pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid || (r < 0 && errno != EINTR)) return;
        if (NowMs() >= deadline_ms) {
            kill(pid, SIGKILL);
            while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
            }
            return;
        }
        usleep(5000);
    }
}

void CloseExtraFds() {
    const int max_fd = std::min(static_cast<int>(sysconf(_SC_OPEN_MAX)), 1024);
    for (int fd = 3; fd < max_fd; ++fd) close(fd);
}

bool IsBlank(const std::vector<uint8_t>& buf) {
    return std::all_of(buf.begin(), buf.end(), [](uint8_t b) { return b == 0x00; }) ||
           std::all_of(buf.begin(), buf.end(), [](uint8_t b) { return b == 0xff; });
}

}  // namespace

bool ApplyBokehOverrides(BokehConfig* config,
                         const std::function<std::string(const std::string&)>& get) {
    const std::string enable = get("vendor.camera.bokeh.enable");
    if (enable == "0" || enable == "false") return false;

    const std::string helper = get("vendor.camera.bokeh.helper");
    if (!helper.empty() && helper[0] == '/') config->helper = helper;

    const std::string cal_path = get("vendor.camera.bokeh.cal_path");
    if (!cal_path.empty() && cal_path[0] == '/') {
        config->cal_path = cal_path;
        config->cal_offset = 0;
    }
    const std::string cal_offset = get("vendor.camera.bokeh.cal_offset");
    if (!cal_offset.empty()) {
        char* end = nullptr;
        const unsigned long long val = std::strtoull(cal_offset.c_str(), &end, 0);
        if (end != cal_offset.c_str() && *end == '\0') config->cal_offset = val;
    }
    return config->Valid();
}

bool ApplyBokehOverrides(BokehConfig* config) {
    return ApplyBokehOverrides(config, [](const std::string& key) {
        return ::android::base::GetProperty(key, "");
    });
}

bool ReadBokehCalibration(const std::string& path, uint64_t offset, uint32_t size,
                          std::vector<uint8_t>* out) {
    if (path.empty() || path[0] != '/' || size == 0 || size > kMaxCalSize || out == nullptr) {
        return false;
    }
    ::android::base::unique_fd fd(open(path.c_str(), O_RDONLY | O_CLOEXEC));
    if (fd.get() < 0) {
        PLOG(DEBUG) << "cannot open bokeh calibration " << path;
        return false;
    }
    std::vector<uint8_t> buf(size);
    size_t got = 0;
    while (got < size) {
        const ssize_t n = pread(fd.get(), buf.data() + got, size - got,
                                static_cast<off_t>(offset + got));
        if (n < 0) {
            if (errno == EINTR) continue;
            PLOG(DEBUG) << "cannot read bokeh calibration " << path << " at " << offset;
            return false;
        }
        if (n == 0) break;
        got += static_cast<size_t>(n);
    }
    if (got != size) {
        LOG(WARNING) << "short bokeh calibration read from " << path << ": " << got << "/" << size;
        return false;
    }
    if (IsBlank(buf)) {
        LOG(WARNING) << "bokeh calibration from " << path << " is blank";
        return false;
    }
    *out = std::move(buf);
    return true;
}

Size BokehMaxSize(const StreamPlanner& planner) {
    const Size full = planner.MaxSize();
    Size best = {};
    for (const auto& mode : planner.Modes()) {
        if (mode.size.Area() >= full.Area()) continue;
        if (mode.field.width > 0.0 && mode.field.width < 0.95) continue;
        if (mode.field.height > 0.0 && mode.field.height < 0.95) continue;
        if (mode.size.Area() > best.Area()) best = mode.size;
    }
    if (best.width <= 0 || best.height <= 0) return full;
    return best;
}

Rect BokehAspectCrop(Size src, Size aspect) {
    if (src.width <= 0 || src.height <= 0 || aspect.width <= 0 || aspect.height <= 0) {
        return {0, 0, src.width, src.height};
    }
    int32_t cw = src.width;
    int32_t ch = src.height;
    if (static_cast<int64_t>(src.width) * aspect.height >
        static_cast<int64_t>(src.height) * aspect.width) {
        ch = src.height & ~1;
        cw = static_cast<int32_t>(static_cast<int64_t>(ch) * aspect.width / aspect.height) & ~1;
    } else {
        cw = src.width & ~1;
        ch = static_cast<int32_t>(static_cast<int64_t>(cw) * aspect.height / aspect.width) & ~1;
    }
    cw = std::max(2, cw);
    ch = std::max(2, ch);
    return {((src.width - cw) / 2) & ~1, ((src.height - ch) / 2) & ~1, cw, ch};
}

std::vector<uint8_t> PackI420ToNv21(const I420Image& image, const Rect& crop) {
    const int32_t x0 = std::clamp(crop.x & ~1, 0, std::max(0, image.width() - 2));
    const int32_t y0 = std::clamp(crop.y & ~1, 0, std::max(0, image.height() - 2));
    const int32_t w = std::min(crop.width & ~1, (image.width() - x0) & ~1);
    const int32_t h = std::min(crop.height & ~1, (image.height() - y0) & ~1);
    if (w <= 0 || h <= 0) return {};

    std::vector<uint8_t> nv21(static_cast<size_t>(w) * h * 3 / 2);
    uint8_t* y_dst = nv21.data();
    for (int32_t r = 0; r < h; ++r) {
        memcpy(y_dst + static_cast<size_t>(r) * w,
               image.y() + static_cast<size_t>(y0 + r) * image.y_stride() + x0,
               static_cast<size_t>(w));
    }
    uint8_t* uv_dst = nv21.data() + static_cast<size_t>(w) * h;
    for (int32_t r = 0; r < h / 2; ++r) {
        const uint8_t* u_src =
                image.u() + static_cast<size_t>(y0 / 2 + r) * image.uv_stride() + x0 / 2;
        const uint8_t* v_src =
                image.v() + static_cast<size_t>(y0 / 2 + r) * image.uv_stride() + x0 / 2;
        uint8_t* dst = uv_dst + static_cast<size_t>(r) * w;
        for (int32_t c = 0; c < w / 2; ++c) {
            dst[2 * c] = v_src[c];
            dst[2 * c + 1] = u_src[c];
        }
    }
    return nv21;
}

bool UnpackNv21ToI420(const uint8_t* nv21, size_t bytes, Size size, bool full_range,
                      I420Image* out) {
    if (nv21 == nullptr || out == nullptr || size.width <= 0 || size.height <= 0 ||
        (size.width & 1) != 0 || (size.height & 1) != 0) {
        return false;
    }
    const size_t y_bytes = static_cast<size_t>(size.width) * size.height;
    const size_t expected = y_bytes * 3 / 2;
    if (bytes != expected) return false;

    out->Resize(size.width, size.height);
    out->full_range = full_range;
    memcpy(out->y(), nv21, y_bytes);
    const uint8_t* uv_src = nv21 + y_bytes;
    for (int32_t r = 0; r < size.height / 2; ++r) {
        const uint8_t* src = uv_src + static_cast<size_t>(r) * size.width;
        uint8_t* u_dst = out->u() + static_cast<size_t>(r) * out->uv_stride();
        uint8_t* v_dst = out->v() + static_cast<size_t>(r) * out->uv_stride();
        for (int32_t c = 0; c < size.width / 2; ++c) {
            v_dst[c] = src[2 * c];
            u_dst[c] = src[2 * c + 1];
        }
    }
    return true;
}

int32_t BokehBlurLevel() {
    const int32_t val = ::android::base::GetIntProperty("vendor.camera.bokeh.blur", kDefaultBlur);
    return std::clamp(val, 0, 100);
}

bool RunBokehIpc(const std::string& helper, const std::vector<uint8_t>& cal,
                 const uint8_t* main_nv21, Size main_size, const uint8_t* aux_nv21, Size aux_size,
                 Size main_crop, Size aux_crop, int32_t focus_x, int32_t focus_y, int32_t blur,
                 float fov, uint32_t flags, std::vector<uint8_t>* out_nv21, int timeout_ms) {
    if (helper.empty() || cal.empty() || cal.size() > kMaxCalSize || main_nv21 == nullptr ||
        aux_nv21 == nullptr || out_nv21 == nullptr || main_size.width <= 0 ||
        main_size.height <= 0 || aux_size.width <= 0 || aux_size.height <= 0 ||
        static_cast<uint32_t>(main_size.width) > kMaxDim ||
        static_cast<uint32_t>(main_size.height) > kMaxDim ||
        static_cast<uint32_t>(aux_size.width) > kMaxDim ||
        static_cast<uint32_t>(aux_size.height) > kMaxDim || (main_size.width & 1) != 0 ||
        (main_size.height & 1) != 0 || (aux_size.width & 1) != 0 || (aux_size.height & 1) != 0) {
        return false;
    }

    int in_pipe[2] = {-1, -1};
    int out_pipe[2] = {-1, -1};
    if (pipe2(in_pipe, O_CLOEXEC) != 0) {
        PLOG(ERROR) << "bokeh pipe2(in) failed";
        return false;
    }
    if (pipe2(out_pipe, O_CLOEXEC) != 0) {
        PLOG(ERROR) << "bokeh pipe2(out) failed";
        close(in_pipe[0]);
        close(in_pipe[1]);
        return false;
    }

    const bool standalone = helper.rfind("/vendor/bin/", 0) != 0;
    const char* const standalone_env[] = {"LD_LIBRARY_PATH=/vendor/lib",
                                          "PATH=/vendor/bin:/system/bin", nullptr};
    char* const* child_env = standalone ? const_cast<char* const*>(standalone_env) : environ;
    char* const child_argv[] = {const_cast<char*>(helper.c_str()), nullptr};

    const pid_t pid = fork();
    if (pid < 0) {
        PLOG(ERROR) << "bokeh fork failed";
        close(in_pipe[0]);
        close(in_pipe[1]);
        close(out_pipe[0]);
        close(out_pipe[1]);
        return false;
    }
    if (pid == 0) {
        dup2(in_pipe[0], STDIN_FILENO);
        dup2(out_pipe[1], STDOUT_FILENO);
        close(in_pipe[0]);
        close(in_pipe[1]);
        close(out_pipe[0]);
        close(out_pipe[1]);
        CloseExtraFds();
        execve(helper.c_str(), child_argv, child_env);
        _exit(127);
    }

    close(in_pipe[0]);
    close(out_pipe[1]);
    ::android::base::unique_fd write_fd(in_pipe[1]);
    ::android::base::unique_fd read_fd(out_pipe[0]);
    fcntl(write_fd.get(), F_SETFL, fcntl(write_fd.get(), F_GETFL, 0) | O_NONBLOCK);
    fcntl(read_fd.get(), F_SETFL, fcntl(read_fd.get(), F_GETFL, 0) | O_NONBLOCK);

    const int64_t deadline_ms = NowMs() + timeout_ms;
    const size_t main_bytes = static_cast<size_t>(main_size.width) * main_size.height * 3 / 2;
    const size_t aux_bytes = static_cast<size_t>(aux_size.width) * aux_size.height * 3 / 2;

    BokehRequestHeader req = {};
    req.magic = kBokehRequestMagic;
    req.version = kBokehProtocolVersion;
    req.main_w = static_cast<uint32_t>(main_size.width);
    req.main_h = static_cast<uint32_t>(main_size.height);
    req.aux_w = static_cast<uint32_t>(aux_size.width);
    req.aux_h = static_cast<uint32_t>(aux_size.height);
    req.main_crop_w = static_cast<uint32_t>(main_crop.width);
    req.main_crop_h = static_cast<uint32_t>(main_crop.height);
    req.aux_crop_w = static_cast<uint32_t>(aux_crop.width);
    req.aux_crop_h = static_cast<uint32_t>(aux_crop.height);
    req.cal_size = static_cast<uint32_t>(cal.size());
    req.focus_x = focus_x;
    req.focus_y = focus_y;
    req.blur = blur;
    req.fov = fov;
    req.flags = flags;

    const bool wrote = WriteAllWithTimeout(write_fd.get(), &req, sizeof(req), deadline_ms) &&
                       WriteAllWithTimeout(write_fd.get(), cal.data(), cal.size(), deadline_ms) &&
                       WriteAllWithTimeout(write_fd.get(), main_nv21, main_bytes, deadline_ms) &&
                       WriteAllWithTimeout(write_fd.get(), aux_nv21, aux_bytes, deadline_ms);
    write_fd.reset();
    if (!wrote) {
        LOG(ERROR) << "bokeh helper write failed or timed out";
        WaitChild(pid, deadline_ms);
        return false;
    }

    BokehResponseHeader resp = {};
    if (!ReadAllWithTimeout(read_fd.get(), &resp, sizeof(resp), deadline_ms)) {
        LOG(ERROR) << "bokeh helper response header read failed or timed out";
        WaitChild(pid, deadline_ms);
        return false;
    }
    if (resp.magic != kBokehResponseMagic || resp.status != 0 ||
        resp.out_w != static_cast<uint32_t>(main_size.width) ||
        resp.out_h != static_cast<uint32_t>(main_size.height) || resp.out_bytes != main_bytes) {
        LOG(ERROR) << "bokeh helper failed: magic=0x" << std::hex << resp.magic << std::dec
                   << " status=" << resp.status << " out=" << resp.out_w << "x" << resp.out_h
                   << " bytes=" << resp.out_bytes;
        WaitChild(pid, deadline_ms);
        return false;
    }

    std::vector<uint8_t> out(main_bytes);
    const bool read_ok = ReadAllWithTimeout(read_fd.get(), out.data(), main_bytes, deadline_ms);
    read_fd.reset();
    WaitChild(pid, deadline_ms);
    if (!read_ok) {
        LOG(ERROR) << "bokeh helper payload read failed or timed out";
        return false;
    }
    *out_nv21 = std::move(out);
    return true;
}

bool RunBokeh(const BokehInfo& info, const I420Image& main_image, const Rect& main_region,
              Size target_size, const I420Image& aux_image, Size main_active, Size aux_active,
              int32_t focus_x, int32_t focus_y, int32_t blur, I420Image* out, int timeout_ms) {
    if (out == nullptr || info.helper.empty() || info.calibration.empty()) return false;
    const Size main_size = {target_size.width & ~1, target_size.height & ~1};
    if (main_size.width <= 0 || main_size.height <= 0) return false;

    I420Image scaled_main;
    const Rect main_src_crop = CenterCropToAspect(main_region, main_size);
    const I420Image* main_ptr = &main_image;
    Rect main_pack_crop = main_src_crop;
    if (main_src_crop.width != main_size.width || main_src_crop.height != main_size.height) {
        scaled_main.Resize(main_size.width, main_size.height);
        scaled_main.full_range = main_image.full_range;
        ScaleToI420(main_image, main_src_crop, &scaled_main);
        main_ptr = &scaled_main;
        main_pack_crop = {0, 0, main_size.width, main_size.height};
    }

    const Rect aux_crop = BokehAspectCrop(aux_image.size(), main_size);
    const std::vector<uint8_t> main_nv21 = PackI420ToNv21(*main_ptr, main_pack_crop);
    const std::vector<uint8_t> aux_nv21 = PackI420ToNv21(aux_image, aux_crop);
    if (main_nv21.empty() || aux_nv21.empty()) return false;

    const Rect main_sensor_rect = BokehAspectCrop(main_active, main_size);
    const Rect aux_sensor_rect = BokehAspectCrop(aux_active, main_size);
    const int32_t fx = std::clamp(focus_x, 0, main_size.width - 1);
    const int32_t fy = std::clamp(focus_y, 0, main_size.height - 1);

    std::vector<uint8_t> out_nv21;
    const int64_t t0 = NowMs();
    const bool ok = RunBokehIpc(info.helper, info.calibration, main_nv21.data(), main_size,
                                aux_nv21.data(), {aux_crop.width, aux_crop.height},
                                {main_sensor_rect.width, main_sensor_rect.height},
                                {aux_sensor_rect.width, aux_sensor_rect.height}, fx, fy,
                                std::clamp(blur, 0, 100), info.fov, 0, &out_nv21, timeout_ms);
    if (!ok) return false;
    LOG(INFO) << "bokeh " << main_size.width << "x" << main_size.height << " (crop "
              << main_sensor_rect.width << "x" << main_sensor_rect.height << "), aux "
              << aux_crop.width << "x" << aux_crop.height << " (crop " << aux_sensor_rect.width
              << "x" << aux_sensor_rect.height << "), focus " << fx << "," << fy << " blur "
              << blur << " in " << (NowMs() - t0) << " ms";
    return UnpackNv21ToI420(out_nv21.data(), out_nv21.size(), main_size, main_image.full_range,
                            out);
}

}  // namespace aidl::android::hardware::camera::mainline