/*
 * Copyright (C) 2026 Aman <duckyduckg65@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND.
 * See LICENSE for the full license text.
 */

// Derive pitches, plane offsets and buffer sizes from the selected Venus layout.

#include "OpenC2BufferAlignment.h"
#include "OpenC2Platform.h"
#ifdef OPENC2_MAINLINE
#include "uapi/mainline/venus_media_info.h"
#else
#include "uapi/msm_media_info.h"
#endif

#include <dlfcn.h>

namespace openc2 {
namespace {

uint32_t mediaFormat(Packing packing) {
    switch (packing) {
        case Packing::Venus:
#ifdef OPENC2_MAINLINE
            // Mainline Linux qcom-venus always aligns linear NV12 to 128x32.
            return COLOR_FMT_NV12_128;
#else
            // Select legacy 128x32 or default 512x512 linear Venus alignment at runtime.
            return OpenC2Platform::IsLegacyVenusLayout()
                    ? COLOR_FMT_NV12_128
                    : COLOR_FMT_NV12_512;
#endif
        case Packing::Ubwc:
            return COLOR_FMT_NV12_UBWC;
        case Packing::Tp10Ubwc:
            return COLOR_FMT_NV12_BPP10_UBWC;
        case Packing::P010:
            return COLOR_FMT_P010;
        case Packing::P010Ubwc:
            return COLOR_FMT_P010_UBWC;
    }
    return 0;
}

bool compressed(Packing packing) {
    return packing == Packing::Ubwc || packing == Packing::Tp10Ubwc ||
           packing == Packing::P010Ubwc;
}

// Keep the 32-bit Venus macros within range even for 10-bit UBWC metadata.
constexpr uint32_t kMaxDimension = 16384;

constexpr uint32_t roundUp(uint32_t value, uint32_t alignment) {
    return (value + alignment - 1) / alignment * alignment;
}

// Consult the linear RGBA allocator only for dimensions absent from gralloc.
void queryAdrenoRgba(uint32_t width, uint32_t height, uint32_t& pixels, uint32_t& rows) {
    using Query = void (*)(int, int, int, int, int, int, int, int, int*, int*);
    static const Query query = []() -> Query {
        void* lib = ::dlopen("libadreno_utils.so", RTLD_NOW | RTLD_LOCAL);
        if (!lib) return nullptr;
        auto fn = reinterpret_cast<Query>(dlsym(lib, "compute_fmt_aligned_width_and_height"));
        if (!fn) ::dlclose(lib);
        return fn;
    }();
    if (!query) return;

    constexpr int kRgba8888 = 28;
    constexpr int kPaddingThreshold = 512;
    int w = 0, h = 0;
    query(width, height, 0, kRgba8888, 1, 0, 0, kPaddingThreshold, &w, &h);
    if (w < static_cast<int>(width) || h < static_cast<int>(height) ||
        w > static_cast<int>(kMaxDimension) || h > static_cast<int>(kMaxDimension)) return;
    if (!pixels) pixels = w;
    if (!rows) rows = h;
}

struct PixelAlignment {
    uint32_t x;
    uint32_t y;
};

PixelAlignment graphicAlignment(uint32_t format) {
    switch (format) {
        case PixFmt::HAL_RGBA_8888:
        case PixFmt::HAL_UYVY:
            return {1, 1};
        case PixFmt::RGBA_UBWC:
            return {64, 16};
        case PixFmt::HAL_YCBCR_420_888:
        case PixFmt::HAL_YCBCR_420_SP:
        case PixFmt::HAL_YV12:
            return {16, 16};
        case PixFmt::VENUS_NV21:
        case PixFmt::HAL_NV12_HEIF:
        case PixFmt::VENUS_NV12:
            return {alignedWidth(1, Packing::Venus), alignedHeight(1, Packing::Venus)};
        case PixFmt::NV12_LINEAR_FLEX:
        case PixFmt::NV12_UBWC_FLEX:
        case PixFmt::NV12_UBWC_FLEX_2:
        case PixFmt::NV12_UBWC_FLEX_4:
        case PixFmt::NV12_UBWC_FLEX_8:
        case PixFmt::VENUS_NV12_UBWC:
        case PixFmt::VENUS_P010:
            return {128, 32};
        case PixFmt::VENUS_TP10_UBWC:
            return {192, 16};
        default:
            return {};
    }
}

}  // namespace

uint32_t alignedWidth(uint32_t pixels, uint32_t halFormat) {
    const auto x = graphicAlignment(halFormat).x;
    return x && pixels <= kMaxDimension ? roundUp(pixels, x) : 0;
}

uint32_t alignedHeight(uint32_t rows, uint32_t halFormat) {
    const auto y = graphicAlignment(halFormat).y;
    return y && rows <= kMaxDimension ? roundUp(rows, y) : 0;
}

C2dLayout c2dLayout(uint32_t width, uint32_t height, uint32_t format,
                    uint32_t grallocPixels, uint32_t grallocRows) {
    if (!width || !height || width > kMaxDimension || height > kMaxDimension) return {};
    Packing packing;
    switch (format) {
        case PixFmt::HAL_RGBA_8888: {
            // The C2D pitch rounds to 128 bytes, while the Adreno linear
            // allocation rounds rows to 256 bytes and preserves image height.
            // Imported pitch and slice height take precedence over either default.
            if (!grallocPixels || !grallocRows) {
                queryAdrenoRgba(width, height, grallocPixels, grallocRows);
            }
            const auto stride = rgbaStride(width, grallocPixels, false);
            auto rowBytes = grallocPixels ? stride : roundUp(width * 4, 256);
            // Adreno linear RGBA allocator adds 1 KiB bank-conflict padding on 2 KiB
            // pitch boundaries, except 8 KiB multiples from 16 KiB onward.
            if (!grallocPixels && rowBytes % 2048 == 0 &&
                (rowBytes < 16384 || rowBytes % 8192 != 0)) {
                rowBytes += 1024;
            }
            const auto rows = grallocRows ? grallocRows : height;
            if (!stride || rows < height || rows > kMaxDimension ||
                uint64_t{rowBytes} * rows > UINT32_MAX - 4095) {
                return {};
            }
            return {stride, 0, roundUp(rowBytes * rows, 4096)};
        }
        case PixFmt::RGBA_UBWC:
            return {rgbaStride(width, 0, true), 0, rgbaSize(width, height, 0, true)};
        case PixFmt::HAL_YCBCR_420_888:
        case PixFmt::HAL_YV12:
        case PixFmt::HAL_YCBCR_420_SP: {
            const auto stride = roundUp(width, 16);
            const auto ySize = stride * height;
            const auto chroma = roundUp(width / 2, format == PixFmt::HAL_YCBCR_420_SP ? 32 : 16);
            return {stride, ySize, roundUp(ySize + 2 * chroma * (height / 2), 4096)};
        }
        case PixFmt::HAL_UYVY: {
            const auto stride = roundUp(width * 2, 64);
            return {stride, 0, roundUp(stride * height, 4096)};
        }
        case PixFmt::VENUS_NV12:
        case PixFmt::VENUS_NV21:
        case PixFmt::HAL_NV12_HEIF:
            packing = Packing::Venus;
            break;
        case PixFmt::VENUS_NV12_UBWC:
            packing = Packing::Ubwc;
            break;
        case PixFmt::VENUS_TP10_UBWC:
            packing = Packing::Tp10Ubwc;
            break;
        case PixFmt::VENUS_P010:
            packing = Packing::P010;
            break;
        default:
            // FLEX and batch allocations have no generic C2D plane layout.
            return {};
    }
    const auto layout = yuvLayout(width, height, packing);
    return {layout.stride, layout.uvOffset, layout.bytes};
}

uint32_t calcStride(uint32_t pixels, Packing packing) {
    if (!pixels || pixels > kMaxDimension) return 0;
    return VENUS_Y_STRIDE(mediaFormat(packing), pixels);
}

uint32_t alignedWidth(uint32_t pixels, Packing packing) {
    const uint32_t stride = calcStride(pixels, packing);
    switch (packing) {
        case Packing::Tp10Ubwc:
            return stride / 4 * 3;
        case Packing::P010:
        case Packing::P010Ubwc:
            return stride / 2;
        default:
            return stride;
    }
}

uint32_t alignedHeight(uint32_t rows, Packing packing) {
    if (!rows || rows > kMaxDimension) return 0;
    return VENUS_Y_SCANLINES(mediaFormat(packing), rows);
}

uint32_t rgbaStride(uint32_t width, uint32_t grallocPixels, bool ubwc) {
    if (!width || width > kMaxDimension) return 0;
    if (ubwc) return VENUS_RGB_STRIDE(COLOR_FMT_RGBA8888_UBWC, width);
    if (!grallocPixels) return VENUS_RGB_STRIDE(COLOR_FMT_RGBA8888, width);
    if (grallocPixels < width || grallocPixels > kMaxDimension) return 0;
    return grallocPixels * 4;
}

uint32_t rgbaSize(uint32_t width, uint32_t height, uint32_t grallocPixels, bool ubwc) {
    const auto stride = rgbaStride(width, grallocPixels, ubwc);
    if (!stride || !height || height > kMaxDimension) return 0;
    if (ubwc) return VENUS_BUFFER_SIZE(COLOR_FMT_RGBA8888_UBWC, width, height);
    const uint64_t bytes = uint64_t{stride} * height;
    return bytes <= UINT32_MAX ? static_cast<uint32_t>(bytes) : 0;
}

uint32_t calcYSize(uint32_t width, uint32_t height, Packing packing) {
    const uint32_t y = calcStride(width, packing) * alignedHeight(height, packing);
    if (!y || !compressed(packing)) return y;
    const auto fmt = mediaFormat(packing);
    const uint32_t meta = VENUS_Y_META_STRIDE(fmt, width) * VENUS_Y_META_SCANLINES(fmt, height);
    return MSM_MEDIA_ALIGN(y, 4096u) + MSM_MEDIA_ALIGN(meta, 4096u);
}

uint32_t calcSize(uint32_t width, uint32_t height, Packing packing) {
    const auto stride = calcStride(width, packing);
    const auto rows = alignedHeight(height, packing);
    if (!stride || !rows) return 0;
    const auto fmt = mediaFormat(packing);
    if (compressed(packing)) return VENUS_BUFFER_SIZE(fmt, width, height);
    // C2D needs the payload. Driver sizeimage and allocator padding are separate.
    return stride * (rows + VENUS_UV_SCANLINES(fmt, height));
}

YuvLayout nv12PortLayout(uint32_t width, uint32_t height, uint32_t halFormat) {
    if (!width || !height || width > kMaxDimension || height > kMaxDimension) return {};
    uint32_t fmt;
    switch (halFormat) {
        case PixFmt::NV12_LINEAR_FLEX:
            fmt = COLOR_FMT_NV12_128;
            break;
        case PixFmt::HAL_NV12_HEIF:
        case PixFmt::VENUS_NV12_HEIF:
            fmt = COLOR_FMT_NV12_512;
            break;
        default:
            return yuvLayout(width, height, Packing::Venus);
    }
    const auto stride = VENUS_Y_STRIDE(fmt, width);
    const auto rows = VENUS_Y_SCANLINES(fmt, height);
    const auto uv = VENUS_UV_SCANLINES(fmt, height);
    return {stride, rows, uv, stride * rows, stride * (rows + uv)};
}

YuvLayout yuvLayout(uint32_t width, uint32_t height, Packing packing) {
    const auto bytes = calcSize(width, height, packing);
    if (!bytes) return {};
    return {calcStride(width, packing), alignedHeight(height, packing),
            VENUS_UV_SCANLINES(mediaFormat(packing), height),
            calcYSize(width, height, packing), bytes};
}

YuvLayout ubwcReadbackLayout(uint32_t width, uint32_t height, bool interlaced) {
    if (!height || height > kMaxDimension) return {};
    // C2D addresses one field, but maps the backing store for both fields.
    auto layout = yuvLayout(width, interlaced ? (height + 1) / 2 : height, Packing::Ubwc);
    if (!layout.bytes) return {};
    // A stacked field has its own Y and UV metadata. Reject interlaced
    // requests outside the driver's two-field allocation range.
    const auto fieldBytes = VENUS_BUFFER_SIZE_USED(
            COLOR_FMT_NV12_UBWC, width, interlaced ? (height + 1) / 2 : height, 0);
    if (interlaced) {
        const auto allocation = VENUS_BUFFER_SIZE_USED(COLOR_FMT_NV12_UBWC, width, height, 1);
        if (uint64_t{fieldBytes} * 2 > allocation) return {};
        layout.bytes = allocation;
    } else {
        layout.bytes = fieldBytes;
    }
    return layout;
}

}  // namespace openc2
