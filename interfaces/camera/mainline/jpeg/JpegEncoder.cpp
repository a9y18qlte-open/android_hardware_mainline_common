/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "MainlineCamera_Jpeg"

#include "jpeg/JpegEncoder.h"

// clang-format off
#include <setjmp.h>
#include <stdio.h>
#include <jpeglib.h>
// clang-format on

#include <algorithm>
#include <array>

#include <android-base/logging.h>

namespace aidl::android::hardware::camera::mainline {

namespace {

// Largest APP1 segment payload: 64 KiB minus the length field.
constexpr size_t kMaxApp1Size = 65533;

// libjpeg's default error handler exits the process; jump back instead.
struct ErrorManager {
    jpeg_error_mgr pub;
    jmp_buf jump;
};

void OnError(j_common_ptr cinfo) {
    char message[JMSG_LENGTH_MAX];
    (*cinfo->err->format_message)(cinfo, message);
    LOG(ERROR) << "libjpeg: " << message;
    longjmp(reinterpret_cast<ErrorManager*>(cinfo->err)->jump, 1);
}

void OnMessage(j_common_ptr cinfo) {
    char message[JMSG_LENGTH_MAX];
    (*cinfo->err->format_message)(cinfo, message);
    LOG(DEBUG) << "libjpeg: " << message;
}

// Writes straight into the output buffer. Data that does not fit goes into a
// spill area and marks the result as failed.
struct Destination {
    jpeg_destination_mgr pub;
    uint8_t* start;
    size_t capacity;
    bool overflow;
    JOCTET spill[256];
};

void InitDestination(j_compress_ptr cinfo) {
    auto* destination = reinterpret_cast<Destination*>(cinfo->dest);
    destination->pub.next_output_byte = destination->start;
    destination->pub.free_in_buffer = destination->capacity;
}

boolean EmptyOutputBuffer(j_compress_ptr cinfo) {
    auto* destination = reinterpret_cast<Destination*>(cinfo->dest);
    destination->overflow = true;
    destination->pub.next_output_byte = destination->spill;
    destination->pub.free_in_buffer = sizeof(destination->spill);
    return TRUE;
}

void TermDestination(j_compress_ptr /*cinfo*/) {}

// Rows of a strip of a JPEG that is encoded in parallel: a multiple of the 16
// rows of a row of MCUs.
constexpr int kStripRows = 256;

// Encodes rows of `image` as a JPEG of their own, with a restart interval of
// `restart_rows` (0: none).
size_t EncodeRows(const I420Image& image, int first_row, int height, int restart_rows, int quality,
                  const std::vector<uint8_t>& app1, uint8_t* output, size_t capacity) {
    const int width = image.width();

    // Only trivially destructible locals from here on: libjpeg errors
    // longjmp() back to the setjmp() below.
    jpeg_compress_struct cinfo;
    ErrorManager error;
    Destination destination;
    JSAMPROW y_rows[16];
    JSAMPROW cb_rows[8];
    JSAMPROW cr_rows[8];
    JSAMPARRAY planes[3] = {y_rows, cb_rows, cr_rows};

    cinfo.err = jpeg_std_error(&error.pub);
    error.pub.error_exit = OnError;
    error.pub.output_message = OnMessage;
    if (setjmp(error.jump)) {
        jpeg_destroy_compress(&cinfo);
        return 0;
    }
    jpeg_create_compress(&cinfo);

    destination.pub.init_destination = InitDestination;
    destination.pub.empty_output_buffer = EmptyOutputBuffer;
    destination.pub.term_destination = TermDestination;
    destination.start = output;
    destination.capacity = capacity;
    destination.overflow = false;
    cinfo.dest = &destination.pub;

    cinfo.image_width = static_cast<JDIMENSION>(width);
    cinfo.image_height = static_cast<JDIMENSION>(height);
    cinfo.input_components = 3;
    cinfo.in_color_space = JCS_YCbCr;
    jpeg_set_defaults(&cinfo);
    jpeg_set_quality(&cinfo, std::clamp(quality, 1, 100), TRUE);
    // Hand over subsampled planes as they are.
    cinfo.raw_data_in = TRUE;
    cinfo.dct_method = JDCT_ISLOW;
    cinfo.restart_in_rows = restart_rows / 16;
    cinfo.comp_info[0].h_samp_factor = 2;
    cinfo.comp_info[0].v_samp_factor = 2;
    cinfo.comp_info[1].h_samp_factor = 1;
    cinfo.comp_info[1].v_samp_factor = 1;
    cinfo.comp_info[2].h_samp_factor = 1;
    cinfo.comp_info[2].v_samp_factor = 1;

    jpeg_start_compress(&cinfo, TRUE);
    if (!app1.empty()) {
        jpeg_write_marker(&cinfo, JPEG_APP0 + 1, app1.data(), static_cast<unsigned>(app1.size()));
    }

    const int chroma_height = (height + 1) / 2;
    const size_t chroma_offset = static_cast<size_t>(first_row / 2) * image.uv_stride();
    auto* y = const_cast<uint8_t*>(image.y()) + static_cast<size_t>(first_row) * image.y_stride();
    auto* u = const_cast<uint8_t*>(image.u()) + chroma_offset;
    auto* v = const_cast<uint8_t*>(image.v()) + chroma_offset;
    while (cinfo.next_scanline < cinfo.image_height) {
        // One MCU row: 16 luma and 8 chroma rows, repeating the last row
        // past the bottom.
        const int first = static_cast<int>(cinfo.next_scanline);
        for (int i = 0; i < 16; ++i) {
            const int row = std::min(first + i, height - 1);
            y_rows[i] = y + static_cast<size_t>(row) * image.y_stride();
        }
        for (int i = 0; i < 8; ++i) {
            const int row = std::min(first / 2 + i, chroma_height - 1);
            cb_rows[i] = u + static_cast<size_t>(row) * image.uv_stride();
            cr_rows[i] = v + static_cast<size_t>(row) * image.uv_stride();
        }
        jpeg_write_raw_data(&cinfo, planes, 16);
    }
    jpeg_finish_compress(&cinfo);

    const size_t size = capacity - destination.pub.free_in_buffer;
    const bool overflow = destination.overflow;
    jpeg_destroy_compress(&cinfo);
    if (overflow) {
        LOG(ERROR) << "JPEG of " << width << "x" << height << " does not fit into " << capacity
                   << " bytes";
        return 0;
    }
    return size;
}

// Offset of the payload of the first segment with `marker`, or of the data after
// it with `after`; 0 if there is none.
size_t FindSegment(const uint8_t* jpeg, size_t size, uint8_t marker, bool after) {
    size_t offset = 2;
    while (offset + 4 <= size && jpeg[offset] == 0xff) {
        const size_t length = static_cast<size_t>(jpeg[offset + 2]) << 8 | jpeg[offset + 3];
        if (jpeg[offset + 1] == marker) return after ? offset + 2 + length : offset + 4;
        offset += 2 + length;
    }
    return 0;
}

// Encodes strips of the image on their own and joins them. Restart markers
// between them say that prediction starts anew there.
size_t EncodeStrips(const I420Image& image, int strip_rows, int quality,
                    const std::vector<uint8_t>& app1, uint8_t* output, size_t capacity,
                    ThreadPool* pool) {
    constexpr uint8_t kStartOfFrame = 0xc0;
    constexpr uint8_t kStartOfScan = 0xda;
    constexpr uint8_t kRestart = 0xd0;
    constexpr size_t kEndSize = 2;
    struct Strip {
        UninitializedVector<uint8_t> data;
        size_t begin = 0;
        size_t end = 0;
    };
    const int height = image.height();
    std::vector<Strip> strips((height + strip_rows - 1) / strip_rows);
    pool->Run(static_cast<int>(strips.size()), [&](int i) {
        Strip& strip = strips[i];
        const int first = i * strip_rows;
        const int rows = std::min(strip_rows, height - first);
        // More than it can take.
        strip.data.resize(static_cast<size_t>(image.width() + 16) * (rows + 16) * 4 + 4096 +
                          (i == 0 ? app1.size() : 0));
        const size_t size = EncodeRows(image, first, rows, strip_rows, quality,
                                       i == 0 ? app1 : std::vector<uint8_t>(), strip.data.data(),
                                       strip.data.size());
        if (size <= kEndSize) return;
        const size_t scan = FindSegment(strip.data.data(), size, kStartOfScan, /*after=*/true);
        if (scan == 0) return;
        strip.begin = i == 0 ? 0 : scan;
        strip.end = size - kEndSize;
    });

    size_t total = kEndSize;
    for (const Strip& strip : strips) {
        if (strip.end <= strip.begin) return 0;
        total += strip.end - strip.begin + kEndSize;
    }
    total -= kEndSize;
    if (total > capacity) {
        LOG(ERROR) << "JPEG of " << image.width() << "x" << height << " does not fit into "
                   << capacity << " bytes";
        return 0;
    }
    Strip& head = strips.front();
    const size_t frame =
            FindSegment(head.data.data(), head.end, kStartOfFrame, /*after=*/false);
    if (frame == 0) return 0;
    head.data[frame + 1] = static_cast<uint8_t>(height >> 8);
    head.data[frame + 2] = static_cast<uint8_t>(height);

    uint8_t* out = output;
    for (size_t i = 0; i < strips.size(); ++i) {
        const Strip& strip = strips[i];
        if (i > 0) {
            *out++ = 0xff;
            *out++ = static_cast<uint8_t>(kRestart + (i - 1) % 8);
        }
        out = std::copy(strip.data.data() + strip.begin, strip.data.data() + strip.end, out);
    }
    *out++ = 0xff;
    *out++ = JPEG_EOI;
    return static_cast<size_t>(out - output);
}

}  // namespace

size_t EncodeJpeg(const I420Image& image, int quality, const std::vector<uint8_t>& app1,
                  uint8_t* output, size_t capacity, ThreadPool* pool) {
    if (app1.size() > kMaxApp1Size) {
        LOG(ERROR) << "APP1 segment too large: " << app1.size();
        return 0;
    }
    // Restart intervals have up to 65535 MCUs.
    const int most = 65535 / std::max((image.width() + 15) / 16, 1) * 16;
    const int strip_rows = std::min(kStripRows, most);
    if (pool != nullptr && image.height() > strip_rows) {
        return EncodeStrips(image, strip_rows, quality, app1, output, capacity, pool);
    }
    return EncodeRows(image, 0, image.height(), 0, quality, app1, output, capacity);
}

void ToFullRange(const I420Image& source, I420Image* image, ThreadPool* pool) {
    if (image != &source) image->Resize(source.width(), source.height());
    if (source.full_range && image == &source) return;
    std::array<uint8_t, 256> luma;
    std::array<uint8_t, 256> chroma;
    for (int i = 0; i < 256; ++i) {
        luma[i] = static_cast<uint8_t>(
                source.full_range ? i : std::clamp((i - 16) * 255 / 219, 0, 255));
        chroma[i] = static_cast<uint8_t>(
                source.full_range ? i : std::clamp((i - 128) * 255 / 224 + 128, 0, 255));
    }
    const auto convert = [&](const uint8_t* in, uint8_t* out, int stride, int first, int last,
                             const std::array<uint8_t, 256>& table) {
        const size_t begin = static_cast<size_t>(first) * stride;
        std::transform(in + begin, in + static_cast<size_t>(last) * stride, out + begin,
                       [&](uint8_t c) { return table[c]; });
    };
    const int height = source.height();
    const int bands = (height + kStripRows - 1) / kStripRows;
    const auto convert_band = [&](int band) {
        const int first = band * kStripRows;
        const int last = std::min(first + kStripRows, height);
        convert(source.y(), image->y(), source.y_stride(), first, last, luma);
        convert(source.u(), image->u(), source.uv_stride(), first / 2, (last + 1) / 2, chroma);
        convert(source.v(), image->v(), source.uv_stride(), first / 2, (last + 1) / 2, chroma);
    };
    if (pool != nullptr) {
        pool->Run(bands, convert_band);
    } else {
        for (int band = 0; band < bands; ++band) convert_band(band);
    }
    image->full_range = true;
}

void ToFullRange(I420Image* image) {
    ToFullRange(*image, image);
}

}  // namespace aidl::android::hardware::camera::mainline
