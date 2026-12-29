/*
 * Copyright (C) 2026 Aman <duckyduckg65@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND.
 * See LICENSE for the full license text.
 */

// Convert RGB surfaces for encoding and read back compressed decoder frames.

#define LOG_TAG "OpenC2C2d"

#include "OpenC2C2d.h"

#include <dlfcn.h>
#ifndef OPENC2_MAINLINE
#include <gr_priv_handle.h>
#include <linux/msm_kgsl.h>
#endif
#include <linux/videodev2.h>
#include <sys/mman.h>
#include <sys/stat.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>

#include "OpenC2Alloc.h"
#include "OpenC2BufferAlignment.h"
#include "OpenC2Debug.h"
#include "OpenC2V4l2.h"

namespace openc2 {

namespace {

#ifndef OPENC2_MAINLINE
static constexpr uint32_t kC2dSurfaceProtected = (1u << 5);  // Protected/secure surface flag
static void* kC2dDummyHostPtr() { return reinterpret_cast<void*>(uintptr_t{0xaaaaaaaa}); }

// A surface is created only when all entry points are available. Keep the
// library loaded for the lifetime of the process, including codec teardown.
struct C2dApi {
    decltype(&::c2dCreateSurface) createSurface = nullptr;
    decltype(&::c2dDestroySurface) destroySurface = nullptr;
    decltype(&::c2dUpdateSurface) updateSurface = nullptr;
    decltype(&::c2dMapAddr) mapAddr = nullptr;
    decltype(&::c2dUnMapAddr) unMapAddr = nullptr;
    decltype(&::c2dDraw) draw = nullptr;
    decltype(&::c2dFinish) finish = nullptr;

    C2dApi() {
        void* handle = ::dlopen("libC2D2.so", RTLD_NOW | RTLD_LOCAL);
        if (!handle) {
            OPENC2_WARN("C2D unavailable: %s", dlerror());
            return;
        }
        createSurface = reinterpret_cast<decltype(createSurface)>(dlsym(handle, "c2dCreateSurface"));
        destroySurface = reinterpret_cast<decltype(destroySurface)>(dlsym(handle, "c2dDestroySurface"));
        updateSurface = reinterpret_cast<decltype(updateSurface)>(dlsym(handle, "c2dUpdateSurface"));
        mapAddr = reinterpret_cast<decltype(mapAddr)>(dlsym(handle, "c2dMapAddr"));
        unMapAddr = reinterpret_cast<decltype(unMapAddr)>(dlsym(handle, "c2dUnMapAddr"));
        draw = reinterpret_cast<decltype(draw)>(dlsym(handle, "c2dDraw"));
        finish = reinterpret_cast<decltype(finish)>(dlsym(handle, "c2dFinish"));
        if (!createSurface || !destroySurface || !updateSurface || !mapAddr ||
            !unMapAddr || !draw || !finish) {
            OPENC2_WARN("Incomplete C2D API, disabling GPU conversion");
            createSurface = nullptr;
            ::dlclose(handle);
        }
    }
};

const C2dApi& c2d() {
    static const C2dApi api;
    return api;
}

template <typename... Args>
C2D_STATUS createSurface(Args... args) {
    const auto create = c2d().createSurface;
    return create ? create(args...) : C2D_STATUS_NOT_SUPPORTED;
}
#endif  // !OPENC2_MAINLINE

static YuvLayout dstLayout(OpenC2C2d::OutputMode mode, uint32_t width, uint32_t height) {
    switch (mode) {
        case OpenC2C2d::OutputMode::NV12:
        case OpenC2C2d::OutputMode::NV21:
            return yuvLayout(width, height, Packing::Venus);
        case OpenC2C2d::OutputMode::YV12: {
            const uint32_t yStride = (width + 15u) & ~15u;
            const uint32_t cStride = ((yStride / 2u) + 15u) & ~15u;
            const uint32_t ySize = yStride * height;
            const uint32_t cSize = cStride * ((height + 1u) / 2u);
            return YuvLayout{yStride, height, (height + 1u) / 2u, ySize, ySize + 2u * cSize};
        }
        case OpenC2C2d::OutputMode::Heif:
            return nv12PortLayout(width, height, PixFmt::HAL_NV12_HEIF);
        case OpenC2C2d::OutputMode::TP10_UBWC:
            return yuvLayout(width, height, Packing::Tp10Ubwc);
        case OpenC2C2d::OutputMode::P010:
            return yuvLayout(width, height, Packing::P010);
        case OpenC2C2d::OutputMode::NV12_UBWC:
            return yuvLayout(width, height, Packing::Ubwc);
    }
    return {};
}

// Fast integer BT.601 RGBA_8888 -> Venus linear NV12 fallback
// Used ONLY for non-UBWC RGBA_8888 if GPU C2D surface setup fails.
static void ConvertLinearRgbaToVenusNv12Cpu(const uint8_t* rgba, uint32_t srcStridePx,
                                            uint8_t* nv12, uint32_t width, uint32_t height,
                                            bool fullRange, OpenC2C2d::OutputMode mode) {
    const auto layout = dstLayout(mode, width, height);
    if (!layout.bytes) return;
    const uint32_t dstStride = layout.stride;
    uint8_t* yPlane = nv12;
    uint8_t* uvPlane = nv12 + layout.uvOffset;
    const uint32_t srcRowBytes = srcStridePx * 4u;

    for (uint32_t y = 0; y < height; ++y) {
        const uint8_t* sRow = rgba + static_cast<size_t>(y) * srcRowBytes;
        uint8_t* yRow = yPlane + static_cast<size_t>(y) * dstStride;
        for (uint32_t x = 0; x < width; ++x) {
            const int r = sRow[x * 4u + 0u];
            const int g = sRow[x * 4u + 1u];
            const int b = sRow[x * 4u + 2u];
            int yv = fullRange
                         ? ((77 * r + 150 * g + 29 * b + 128) >> 8)
                         : (((66 * r + 129 * g + 25 * b + 128) >> 8) + 16);
            yRow[x] = static_cast<uint8_t>(std::clamp(yv, 0, 255));
        }
    }

    for (uint32_t y = 0; y + 1u < height; y += 2u) {
        const uint8_t* s0 = rgba + static_cast<size_t>(y) * srcRowBytes;
        const uint8_t* s1 = rgba + static_cast<size_t>(y + 1u) * srcRowBytes;
        uint8_t* uvRow = uvPlane + static_cast<size_t>(y / 2u) * dstStride;
        for (uint32_t x = 0; x + 1u < width; x += 2u) {
            const uint32_t o0 = x * 4u;
            const uint32_t o1 = (x + 1u) * 4u;
            const int r = (s0[o0 + 0] + s0[o1 + 0] + s1[o0 + 0] + s1[o1 + 0] + 2) >> 2;
            const int g = (s0[o0 + 1] + s0[o1 + 1] + s1[o0 + 1] + s1[o1 + 1] + 2) >> 2;
            const int b = (s0[o0 + 2] + s0[o1 + 2] + s1[o0 + 2] + s1[o1 + 2] + 2) >> 2;
            int u, v;
            if (fullRange) {
                u = ((-43 * r - 85 * g + 128 * b + 128) >> 8) + 128;
                v = ((128 * r - 107 * g - 21 * b + 128) >> 8) + 128;
            } else {
                u = ((-38 * r - 74 * g + 112 * b + 128) >> 8) + 128;
                v = ((112 * r - 94 * g - 18 * b + 128) >> 8) + 128;
            }
            uvRow[x + 0u] = static_cast<uint8_t>(std::clamp(u, 0, 255));
            uvRow[x + 1u] = static_cast<uint8_t>(std::clamp(v, 0, 255));
        }
    }
}

}  // namespace

OpenC2C2d::~OpenC2C2d() {
    reset();
}

void OpenC2C2d::enableSecureContext(bool enable) {
    std::lock_guard<std::mutex> lk(mLock);
    mSecureContext = enable;
}

void OpenC2C2d::setRotation(int32_t rotationDegrees) {
    std::lock_guard<std::mutex> lk(mLock);
#ifndef OPENC2_MAINLINE
    // C2D rotates counter-clockwise whereas Android rotates clockwise (swap 90 <-> 270).
    switch (rotationDegrees) {
        case kRotate90:
            mRotation = C2D_TARGET_ROTATE_270;
            break;
        case kRotate180:
            mRotation = C2D_TARGET_ROTATE_180;
            break;
        case kRotate270:
            mRotation = C2D_TARGET_ROTATE_90;
            break;
        default:
            mRotation = C2D_TARGET_ROTATE_0;
            break;
    }
#else
    mRotation = static_cast<uint32_t>(rotationDegrees);
#endif
}

void OpenC2C2d::setMirror(int32_t mirrorMode) {
    std::lock_guard<std::mutex> lk(mLock);
#ifndef OPENC2_MAINLINE
    // Bit 0 = vertical flip, bit 1 = horizontal flip (matches OpenC2Encoder::applyMirrorLocked).
    uint32_t flags = 0;
    if ((mirrorMode & 1) != 0) flags |= C2D_TARGET_MIRROR_V;
    if ((mirrorMode & 2) != 0) flags |= C2D_TARGET_MIRROR_H;
    mMirror = flags;
#else
    mMirror = static_cast<uint32_t>(mirrorMode & 3);
#endif
}

void OpenC2C2d::clearDstGpuMapsLocked() {
#ifndef OPENC2_MAINLINE
    const auto unmap = c2d().unMapAddr;
    for (auto& [inode, entry] : mDstGpuMaps) {
        if (unmap && entry.gpuAddr) {
            unmap(entry.gpuAddr);
        }
    }
    mDstGpuMaps.clear();
#endif
}

void OpenC2C2d::clearSurfacesLocked() {
#ifndef OPENC2_MAINLINE
    clearDstGpuMapsLocked();
    if (mSrcSurface) {
        c2d().destroySurface(mSrcSurface);
        mSrcSurface = 0;
    }
    if (mDstSurface) {
        c2d().destroySurface(mDstSurface);
        mDstSurface = 0;
    }
    std::memset(&mSrcRgbDef, 0, sizeof(mSrcRgbDef));
    std::memset(&mSrcYuvDef, 0, sizeof(mSrcYuvDef));
    std::memset(&mDstYuvDef, 0, sizeof(mDstYuvDef));
    std::memset(&mBlit, 0, sizeof(mBlit));
#endif
    mConfigured = false;
    mSrcBufSize = 0;
}

void OpenC2C2d::reset() {
    std::lock_guard<std::mutex> lk(mLock);
    clearSurfacesLocked();
    mConfigured = false;
    mUsingGpuC2d = false;
    mYuvMode = false;
    mSrcYuvUbwc = false;
    mInterlaced = false;
    mWidth = 0;
    mHeight = 0;
    mDstWidth = 0;
    mDstHeight = 0;
    mSrcStridePixels = 0;
    mFlags = 0;
    mFullRange = false;
#ifndef OPENC2_MAINLINE
    mRotation = C2D_TARGET_ROTATE_0;
#else
    mRotation = 0;
#endif
    mMirror = 0;
    mV4l2OutFmt = 0;
    mSrcBufSize = 0;
    mOutputBufSize = 0;
    mSrcYSize = 0;
    mDstYSize = 0;
    mDstPlane2Offset = 0;
}

bool OpenC2C2d::needsYuvReconfig(uint32_t width, uint32_t height, bool interlaced,
                                 bool srcUbwc) const {
    std::lock_guard<std::mutex> lk(mLock);
    return !mConfigured || !mYuvMode || mSrcYuvUbwc != srcUbwc ||
           mWidth != width || mHeight != height || mInterlaced != interlaced;
}

bool OpenC2C2d::DeinterlaceVenusNv12Cpu(const uint8_t* src, uint8_t* dst,
                                        uint32_t width, uint32_t height) {
    if (!src || !dst || width == 0 || height == 0) return false;
    const auto layout = dstLayout(OutputMode::NV12, width, height);
    if (!layout.bytes) return false;
    const uint32_t stride = layout.stride;
    const size_t yPlaneBytes = layout.uvOffset;

    // Top-field bob deinterlace on Y plane: copy even rows, vertically interpolate odd rows.
    for (uint32_t y = 0; y < height; y += 2u) {
        const uint8_t* sEven = src + static_cast<size_t>(y) * stride;
        uint8_t* dEven = dst + static_cast<size_t>(y) * stride;
        std::memcpy(dEven, sEven, width);
        if (y + 1u < height) {
            uint8_t* dOdd = dst + static_cast<size_t>(y + 1u) * stride;
            const uint8_t* sNext = (y + 2u < height)
                                       ? (src + static_cast<size_t>(y + 2u) * stride)
                                       : sEven;
            for (uint32_t x = 0; x < width; ++x) {
                dOdd[x] = static_cast<uint8_t>((static_cast<uint32_t>(sEven[x]) +
                                                static_cast<uint32_t>(sNext[x]) + 1u) >> 1);
            }
        }
    }

    // Top-field bob deinterlace on interleaved UV plane (height / 2 rows, width bytes per row).
    const uint32_t uvH = (height + 1u) / 2u;
    const uint8_t* srcUv = src + yPlaneBytes;
    uint8_t* dstUv = dst + yPlaneBytes;
    for (uint32_t y = 0; y < uvH; y += 2u) {
        const uint8_t* sEven = srcUv + static_cast<size_t>(y) * stride;
        uint8_t* dEven = dstUv + static_cast<size_t>(y) * stride;
        std::memcpy(dEven, sEven, width);
        if (y + 1u < uvH) {
            uint8_t* dOdd = dstUv + static_cast<size_t>(y + 1u) * stride;
            const uint8_t* sNext = (y + 2u < uvH)
                                       ? (srcUv + static_cast<size_t>(y + 2u) * stride)
                                       : sEven;
            for (uint32_t x = 0; x < width; ++x) {
                dOdd[x] = static_cast<uint8_t>((static_cast<uint32_t>(sEven[x]) +
                                                static_cast<uint32_t>(sNext[x]) + 1u) >> 1);
            }
        }
    }
    return true;
}

bool OpenC2C2d::configureYuvToYuv(uint32_t width, uint32_t height, bool interlaced) {
    if (width == 0 || height == 0) return false;
    std::lock_guard<std::mutex> lk(mLock);

    clearSurfacesLocked();

    const auto layout = dstLayout(OutputMode::NV12, width, height);
    if (!layout.bytes) return false;
    const uint32_t stride = layout.stride;
    const uint32_t bufSize = layout.bytes;
    const uint32_t ySize = layout.uvOffset;

#ifndef OPENC2_MAINLINE
    const uint32_t secFlag = mSecureContext ? kC2dSurfaceProtected : 0u;
    const auto yuvSurfType = static_cast<C2D_SURFACE_TYPE>(
        C2D_SURFACE_YUV_HOST | C2D_SURFACE_WITH_PHYS | C2D_SURFACE_WITH_PHYS_DUMMY | secFlag);

    // Configure C2D surface parameters for
    // Venus NV12 (0x7fa30c04) -> Venus NV12 deinterlace.
    mSrcYuvDef.format = C2D_COLOR_FORMAT_420_NV12;
    mSrcYuvDef.width = width;
    mSrcYuvDef.height = height;
    mSrcYuvDef.plane0 = kC2dDummyHostPtr();
    mSrcYuvDef.phys0 = kC2dDummyHostPtr();
    mSrcYuvDef.stride0 = static_cast<int32>(stride);
    mSrcYuvDef.plane1 = kC2dDummyHostPtr();
    mSrcYuvDef.phys1 = kC2dDummyHostPtr();
    mSrcYuvDef.stride1 = static_cast<int32>(stride);
    mSrcYuvDef.plane2 = nullptr;
    mSrcYuvDef.phys2 = nullptr;
    mSrcYuvDef.stride2 = static_cast<int32>(stride);

    mDstYuvDef = mSrcYuvDef;

    C2D_STATUS srcSt = createSurface(&mSrcSurface, C2D_SOURCE, yuvSurfType, &mSrcYuvDef);
    C2D_STATUS dstSt = C2D_STATUS_NOT_SUPPORTED;
    if (srcSt == C2D_STATUS_OK) {
        dstSt = createSurface(&mDstSurface, C2D_TARGET, yuvSurfType, &mDstYuvDef);
    }

    if (srcSt == C2D_STATUS_OK && dstSt == C2D_STATUS_OK && bufSize > 0) {
        const uint32_t srcRectH = interlaced ? ((height + 1u) >> 1) : height;
        mBlit.surface_id = mSrcSurface;
        mBlit.source_rect.x = 0;
        mBlit.source_rect.y = 0;
        mBlit.source_rect.width = static_cast<int32>(width << 16);
        mBlit.source_rect.height = static_cast<int32>(srcRectH << 16);
        mBlit.target_rect.x = 0;
        mBlit.target_rect.y = 0;
        mBlit.target_rect.width = static_cast<int32>(width << 16);
        mBlit.target_rect.height = static_cast<int32>(height << 16);
        // Enable bilinear vertical interpolation and source rect cropping when bob-deinterlacing.
        mBlit.config_mask = C2D_ALPHA_BLEND_NONE |
                            C2D_NO_ANTIALIASING_BIT |
                            C2D_TARGET_RECT_BIT |
                            (interlaced ? C2D_SOURCE_RECT_BIT : C2D_NO_BILINEAR_BIT);

        mConfigured = true;
        mUsingGpuC2d = true;
        mYuvMode = true;
        mSrcYuvUbwc = false;
        mInterlaced = interlaced;
        mWidth = width;
        mHeight = height;
        mDstWidth = width;
        mDstHeight = height;
        mOutputMode = OutputMode::NV12;
        mV4l2OutFmt = V4L2_PIX_FMT_NV12;
        mSrcBufSize = bufSize;
        mOutputBufSize = bufSize;
        mSrcYSize = ySize;
        mDstYSize = ySize;

        OPENC2_DEBUG("C2D GPU YUV configured: NV12 %ux%u interlaced=%d secure=%d outSize=%u",
              width, height, interlaced ? 1 : 0, mSecureContext ? 1 : 0, mOutputBufSize);
        return true;
    }

    OPENC2_WARN("Direct libC2D2 YUV surface creation failed (srcSt=%d dstSt=%d %ux%u)",
          static_cast<int>(srcSt), static_cast<int>(dstSt), width, height);
    clearSurfacesLocked();
#else
    (void)stride;
#endif  // !OPENC2_MAINLINE

    if (!mSecureContext && bufSize > 0) {
        mConfigured = true;
        mUsingGpuC2d = false;
        mYuvMode = true;
        mSrcYuvUbwc = false;
        mInterlaced = interlaced;
        mWidth = width;
        mHeight = height;
        mDstWidth = width;
        mDstHeight = height;
        mOutputMode = OutputMode::NV12;
        mV4l2OutFmt = V4L2_PIX_FMT_NV12;
        mSrcBufSize = bufSize;
        mOutputBufSize = bufSize;
        mSrcYSize = ySize;
        mDstYSize = ySize;
        OPENC2_WARN("Falling back to CPU bob-deinterlace: NV12 %ux%u outSize=%u",
              width, height, mOutputBufSize);
        return true;
    }

    mConfigured = false;
    return false;
}

bool OpenC2C2d::configureUbwcNv12ToLinearNv12(uint32_t width, uint32_t height, bool interlaced) {
#ifdef OPENC2_MAINLINE
    (void)width;
    (void)height;
    (void)interlaced;
    return false;
#else
    if (width == 0 || height == 0) return false;
    std::lock_guard<std::mutex> lk(mLock);

    clearSurfacesLocked();

    // Matches msm_media_info.h (interlaced UBWC stores two stacked (height+1)>>1 fields)
    // and C2D interlaced surface configuration.
    const uint32_t srcH = interlaced ? ((height + 1u) >> 1) : height;
    const auto source = ubwcReadbackLayout(width, height, interlaced);
    if (!source.bytes) return false;
    const uint32_t srcStride = source.stride;
    const uint32_t srcYSize = source.uvOffset;
    const uint32_t srcBufSize = source.bytes;

    const auto layout = dstLayout(OutputMode::NV12, width, height);
    if (!layout.bytes) return false;
    const uint32_t dstStride = layout.stride;
    const uint32_t dstBufSize = layout.bytes;
    const uint32_t dstYSize = layout.uvOffset;

    const uint32_t secFlag = mSecureContext ? kC2dSurfaceProtected : 0u;
    const auto yuvSurfType = static_cast<C2D_SURFACE_TYPE>(
        C2D_SURFACE_YUV_HOST | C2D_SURFACE_WITH_PHYS | C2D_SURFACE_WITH_PHYS_DUMMY | secFlag);

    mSrcYuvDef.format = C2D_COLOR_FORMAT_420_NV12 | C2D_FORMAT_UBWC_COMPRESSED;
    mSrcYuvDef.width = width;
    mSrcYuvDef.height = srcH;
    mSrcYuvDef.plane0 = kC2dDummyHostPtr();
    mSrcYuvDef.phys0 = kC2dDummyHostPtr();
    mSrcYuvDef.stride0 = static_cast<int32>(srcStride);
    mSrcYuvDef.plane1 = kC2dDummyHostPtr();
    mSrcYuvDef.phys1 = kC2dDummyHostPtr();
    mSrcYuvDef.stride1 = static_cast<int32>(srcStride);
    mSrcYuvDef.plane2 = nullptr;
    mSrcYuvDef.phys2 = nullptr;
    mSrcYuvDef.stride2 = static_cast<int32>(srcStride);

    mDstYuvDef.format = C2D_COLOR_FORMAT_420_NV12;
    mDstYuvDef.width = width;
    mDstYuvDef.height = height;
    mDstYuvDef.plane0 = kC2dDummyHostPtr();
    mDstYuvDef.phys0 = kC2dDummyHostPtr();
    mDstYuvDef.stride0 = static_cast<int32>(dstStride);
    mDstYuvDef.plane1 = kC2dDummyHostPtr();
    mDstYuvDef.phys1 = kC2dDummyHostPtr();
    mDstYuvDef.stride1 = static_cast<int32>(dstStride);
    mDstYuvDef.plane2 = nullptr;
    mDstYuvDef.phys2 = nullptr;
    mDstYuvDef.stride2 = static_cast<int32>(dstStride);

    C2D_STATUS srcSt = createSurface(&mSrcSurface, C2D_SOURCE, yuvSurfType, &mSrcYuvDef);
    C2D_STATUS dstSt = C2D_STATUS_NOT_SUPPORTED;
    if (srcSt == C2D_STATUS_OK) {
        dstSt = createSurface(&mDstSurface, C2D_TARGET, yuvSurfType, &mDstYuvDef);
    }

    if (srcSt == C2D_STATUS_OK && dstSt == C2D_STATUS_OK && dstBufSize > 0) {
        mBlit.surface_id = mSrcSurface;
        mBlit.source_rect.x = 0;
        mBlit.source_rect.y = 0;
        mBlit.source_rect.width = static_cast<int32>(width << 16);
        mBlit.source_rect.height = static_cast<int32>(srcH << 16);
        mBlit.target_rect.x = 0;
        mBlit.target_rect.y = 0;
        mBlit.target_rect.width = static_cast<int32>(width << 16);
        mBlit.target_rect.height = static_cast<int32>(height << 16);
        mBlit.config_mask = C2D_ALPHA_BLEND_NONE |
                            C2D_NO_ANTIALIASING_BIT |
                            C2D_TARGET_RECT_BIT |
                            (interlaced ? 0u : C2D_NO_BILINEAR_BIT);

        mConfigured = true;
        mUsingGpuC2d = true;
        mYuvMode = true;
        mSrcYuvUbwc = true;
        mInterlaced = interlaced;
        mWidth = width;
        mHeight = height;
        mDstWidth = width;
        mDstHeight = height;
        mOutputMode = OutputMode::NV12;
        mV4l2OutFmt = V4L2_PIX_FMT_NV12;
        mSrcBufSize = srcBufSize;
        mOutputBufSize = dstBufSize;
        mSrcYSize = srcYSize;
        mDstYSize = dstYSize;

        OPENC2_DEBUG("C2D GPU UBWC->NV12 configured: %ux%u (srcH=%u interlaced=%d srcSize=%u dstSize=%u)",
              width, height, srcH, interlaced ? 1 : 0, mSrcBufSize, mOutputBufSize);
        return true;
    }

    OPENC2_WARN("Direct libC2D2 UBWC->NV12 surface creation failed (srcSt=%d dstSt=%d %ux%u)",
          static_cast<int>(srcSt), static_cast<int>(dstSt), width, height);
    clearSurfacesLocked();
    mConfigured = false;
    return false;
#endif  // !OPENC2_MAINLINE
}

bool OpenC2C2d::needsReconfig(uint32_t width, uint32_t height,
                             uint32_t srcStridePixels, int32_t privateHandleFlags, uint32_t srcRows) const {
    std::lock_guard<std::mutex> lk(mLock);
    if (!mConfigured || mYuvMode) return true;
#ifdef OPENC2_MAINLINE
    constexpr int32_t ubwcMask = 0;
    const bool isUbwcSrc = false;
#else
    const int32_t ubwcMask = private_handle_t::PRIV_FLAGS_UBWC_ALIGNED |
                             private_handle_t::PRIV_FLAGS_UBWC_ALIGNED_PI;
    const bool isUbwcSrc = (privateHandleFlags & ubwcMask) != 0;
#endif
    const auto rgb = c2dLayout(width, height, isUbwcSrc ? PixFmt::RGBA_UBWC : PixFmt::HAL_RGBA_8888,
                               srcStridePixels, srcRows);
    return mWidth != width || mHeight != height || mSrcBufSize != rgb.bytes ||
           mSrcStridePixels != rgb.stride / 4 ||
           (mFlags & ubwcMask) != (privateHandleFlags & ubwcMask);
}

bool OpenC2C2d::configureRgbaToYuv(uint32_t width, uint32_t height,
                                  uint32_t srcStridePixels, int32_t privateHandleFlags,
                                  OutputMode preferredOutput, bool fullRange, uint32_t srcRows) {
    if (width == 0 || height == 0) return false;
    std::lock_guard<std::mutex> lk(mLock);

    clearSurfacesLocked();

#ifdef OPENC2_MAINLINE
    const bool isUbwcSrc = false;
    const int32_t effectiveFlags = privateHandleFlags;
#else
    const int32_t ubwcMask = private_handle_t::PRIV_FLAGS_UBWC_ALIGNED |
                             private_handle_t::PRIV_FLAGS_UBWC_ALIGNED_PI;
    const bool isUbwcSrc = (privateHandleFlags & ubwcMask) != 0;
    const int32_t effectiveFlags =
        privateHandleFlags | (fullRange ? private_handle_t::PRIV_FLAGS_ITU_R_601_FR : 0);
#endif

    const auto rgb = c2dLayout(width, height, isUbwcSrc ? PixFmt::RGBA_UBWC : PixFmt::HAL_RGBA_8888,
                               srcStridePixels, srcRows);
    if (!rgb.bytes) return false;
    const uint32_t rgbStrideBytes = rgb.stride;
    const uint32_t stridePx = rgbStrideBytes / 4u;

    uint32_t v4l2Fmt = V4L2_PIX_FMT_NV12;
#ifndef OPENC2_MAINLINE
    uint32_t dstW = width;
    uint32_t dstH = height;
    if (mRotation == C2D_TARGET_ROTATE_90 || mRotation == C2D_TARGET_ROTATE_270) {
        std::swap(dstW, dstH);
    }

    v4l2Fmt = V4L2_PIX_FMT_NV12_UBWC;
    uint32_t c2dDstFmt = C2D_COLOR_FORMAT_420_NV12 | C2D_FORMAT_UBWC_COMPRESSED;
    switch (preferredOutput) {
        case OutputMode::Heif:
            v4l2Fmt = V4L2_PIX_FMT_NV12_512;
            c2dDstFmt = C2D_COLOR_FORMAT_420_NV12;
            break;
        case OutputMode::NV12:
            v4l2Fmt = V4L2_PIX_FMT_NV12;
            c2dDstFmt = C2D_COLOR_FORMAT_420_NV12;
            break;
        case OutputMode::NV21:
            v4l2Fmt = V4L2_PIX_FMT_NV21;
            c2dDstFmt = C2D_COLOR_FORMAT_420_NV21;
            break;
        case OutputMode::YV12:
            v4l2Fmt = V4L2_PIX_FMT_YVU420;
            c2dDstFmt = C2D_COLOR_FORMAT_420_YV12;
            break;
        case OutputMode::TP10_UBWC:
            v4l2Fmt = V4L2_PIX_FMT_NV12_TP10_UBWC;
            c2dDstFmt = C2D_COLOR_FORMAT_420_TP10 | C2D_FORMAT_UBWC_COMPRESSED;
            break;
        case OutputMode::P010:
            v4l2Fmt = V4L2_PIX_FMT_SDE_Y_CBCR_H2V2_P010_VENUS;
            c2dDstFmt = C2D_COLOR_FORMAT_420_P010;
            break;
        case OutputMode::NV12_UBWC:
        default:
            v4l2Fmt = V4L2_PIX_FMT_NV12_UBWC;
            c2dDstFmt = C2D_COLOR_FORMAT_420_NV12 | C2D_FORMAT_UBWC_COMPRESSED;
            break;
    }
    if (effectiveFlags & private_handle_t::PRIV_FLAGS_ITU_R_601_FR) {
        c2dDstFmt |= C2D_FORMAT_BT601_FULLRANGE;
    }

    const auto layout = dstLayout(preferredOutput, dstW, dstH);
    if (!layout.bytes) return false;
    const uint32_t dstStride = layout.stride;
    const uint32_t dstSize = layout.bytes;
    const uint32_t dstYSize = layout.uvOffset;
    uint32_t dstC2Stride = dstStride;
    uint32_t dstPlane2Offset = 0;
    if (preferredOutput == OutputMode::YV12) {
        dstC2Stride = ((dstStride / 2u) + 15u) & ~15u;
        dstPlane2Offset = dstYSize + dstC2Stride * layout.uvRows;
    }

    // 1. Source RGBA_8888 surface definition
    mSrcRgbDef.format = C2D_COLOR_FORMAT_8888_RGBA |
                        C2D_FORMAT_SWAP_ENDIANNESS |
                        C2D_FORMAT_PREMULTIPLIED;
    if (isUbwcSrc) {
        mSrcRgbDef.format |= C2D_FORMAT_UBWC_COMPRESSED;
    }
    mSrcRgbDef.width = width;
    mSrcRgbDef.height = height;
    mSrcRgbDef.buffer = kC2dDummyHostPtr();
    mSrcRgbDef.phys = kC2dDummyHostPtr();
    mSrcRgbDef.stride = static_cast<int32>(rgbStrideBytes);

    const uint32_t secFlag = mSecureContext ? kC2dSurfaceProtected : 0u;

    C2D_STATUS srcSt = createSurface(
        &mSrcSurface, C2D_SOURCE,
        static_cast<C2D_SURFACE_TYPE>(C2D_SURFACE_RGB_HOST |
                                      C2D_SURFACE_WITH_PHYS |
                                      C2D_SURFACE_WITH_PHYS_DUMMY |
                                      secFlag),
        &mSrcRgbDef);

    // 2. Destination Venus YUV surface definition
    mDstYuvDef.format = c2dDstFmt;
    mDstYuvDef.width = dstW;
    mDstYuvDef.height = dstH;
    mDstYuvDef.plane0 = kC2dDummyHostPtr();
    mDstYuvDef.phys0 = kC2dDummyHostPtr();
    mDstYuvDef.stride0 = static_cast<int32>(dstStride);
    mDstYuvDef.plane1 = kC2dDummyHostPtr();
    mDstYuvDef.phys1 = kC2dDummyHostPtr();
    mDstYuvDef.stride1 = static_cast<int32>(dstC2Stride);
    mDstYuvDef.plane2 = (dstPlane2Offset > 0) ? kC2dDummyHostPtr() : nullptr;
    mDstYuvDef.phys2 = (dstPlane2Offset > 0) ? kC2dDummyHostPtr() : nullptr;
    mDstYuvDef.stride2 = static_cast<int32>(dstC2Stride);

    C2D_STATUS dstSt = C2D_STATUS_NOT_SUPPORTED;
    if (srcSt == C2D_STATUS_OK) {
        dstSt = createSurface(
            &mDstSurface, C2D_TARGET,
            static_cast<C2D_SURFACE_TYPE>(C2D_SURFACE_YUV_HOST |
                                          C2D_SURFACE_WITH_PHYS |
                                          C2D_SURFACE_WITH_PHYS_DUMMY |
                                          secFlag),
            &mDstYuvDef);
    }

    if (srcSt == C2D_STATUS_OK && dstSt == C2D_STATUS_OK && dstSize > 0) {
        mBlit.surface_id = mSrcSurface;
        mBlit.source_rect.x = 0;
        mBlit.source_rect.y = 0;
        mBlit.source_rect.width = static_cast<int32>(width << 16);
        mBlit.source_rect.height = static_cast<int32>(height << 16);
        mBlit.target_rect.x = 0;
        mBlit.target_rect.y = 0;
        // C2D target_rect uses pre-rotation dimensions when 90/270-degree rotation is active.
        const bool rot90or270 =
            (mRotation == C2D_TARGET_ROTATE_90 || mRotation == C2D_TARGET_ROTATE_270);
        mBlit.target_rect.width = static_cast<int32>((rot90or270 ? dstH : dstW) << 16);
        mBlit.target_rect.height = static_cast<int32>((rot90or270 ? dstW : dstH) << 16);
        mBlit.config_mask = C2D_ALPHA_BLEND_NONE |
                            C2D_NO_BILINEAR_BIT |
                            C2D_NO_ANTIALIASING_BIT |
                            C2D_TARGET_RECT_BIT;

        mConfigured = true;
        mUsingGpuC2d = true;
        mYuvMode = false;
        mInterlaced = false;
        mWidth = width;
        mHeight = height;
        mDstWidth = dstW;
        mDstHeight = dstH;
        mSrcStridePixels = stridePx;
        mSrcBufSize = rgb.bytes;
        mFlags = effectiveFlags;
        mFullRange = fullRange;
        mOutputMode = preferredOutput;
        mV4l2OutFmt = v4l2Fmt;
        mOutputBufSize = dstSize;
        mDstYSize = dstYSize;
        mDstPlane2Offset = dstPlane2Offset;

        OPENC2_DEBUG("C2D GPU CSC configured: RGBA_8888(ubwc=%d stride=%u) %ux%u -> %ux%u v4l2Fmt=%s(0x%x) outSize=%u",
              isUbwcSrc ? 1 : 0, stridePx, width, height, dstW, dstH,
              V4l2Device::V4l2PixFmtName(mV4l2OutFmt), mV4l2OutFmt, mOutputBufSize);
        return true;
    }

    OPENC2_WARN("Direct libC2D2 surface creation failed (srcSt=%d dstSt=%d ubwc=%d %ux%u)",
          static_cast<int>(srcSt), static_cast<int>(dstSt), isUbwcSrc ? 1 : 0, width, height);
    clearSurfacesLocked();
#endif  // !OPENC2_MAINLINE

    // Fallback for linear non-secure 8-bit RGBA_8888 -> linear NV12 only
#ifndef OPENC2_MAINLINE
    const bool noRotation = (mRotation == C2D_TARGET_ROTATE_0);
#else
    const bool noRotation = (mRotation == 0);
#endif
    if (!isUbwcSrc && !mSecureContext && noRotation && mMirror == 0 &&
        (preferredOutput == OutputMode::NV12_UBWC || preferredOutput == OutputMode::NV12 ||
         preferredOutput == OutputMode::Heif)) {
        // A CPU writer cannot produce compressed output. Retain explicit
        // linear packing when the driver requested a particular pitch.
        const bool compressed = preferredOutput == OutputMode::NV12_UBWC;
        const OutputMode cpuOutMode = compressed ? OutputMode::NV12 : preferredOutput;
        const auto cpuLayout = dstLayout(cpuOutMode, width, height);
        if (!cpuLayout.bytes) return false;
        mConfigured = true;
        mUsingGpuC2d = false;
        mYuvMode = false;
        mInterlaced = false;
        mWidth = width;
        mHeight = height;
        mDstWidth = width;
        mDstHeight = height;
        mSrcStridePixels = stridePx;
        mSrcBufSize = rgb.bytes;
        mFlags = effectiveFlags;
        mFullRange = fullRange;
        mOutputMode = cpuOutMode;
        mV4l2OutFmt = compressed ? V4L2_PIX_FMT_NV12 : v4l2Fmt;
        mOutputBufSize = cpuLayout.bytes;
        mDstYSize = cpuLayout.uvOffset;
        OPENC2_WARN("Falling back to CPU BT.601 CSC: linear RGBA_8888 %ux%u -> NV12 outSize=%u",
              width, height, mOutputBufSize);
        return true;
    }

    mConfigured = false;
    return false;
}

bool OpenC2C2d::convert(int srcFd, uint32_t srcSize,
                       int dstFd, void* dstVaddr, uint32_t dstSize, uint32_t srcOffset) {
    return convertTimed(srcFd, srcSize, dstFd, dstVaddr, dstSize, srcOffset, nullptr);
}

bool OpenC2C2d::convertTimed(int srcFd, uint32_t srcSize, int dstFd, void* dstVaddr,
                            uint32_t dstSize, uint32_t srcOffset, Timings* timings) {
    if (timings) *timings = {};
    [[maybe_unused]] const auto measure = [timings](uint64_t Timings::*field, auto fn, auto... args) {
        if (!timings) return fn(args...);
        using namespace std::chrono;
        const auto start = steady_clock::now();
        const auto status = fn(args...);
        timings->*field += duration_cast<nanoseconds>(steady_clock::now() - start).count();
        return status;
    };
    std::lock_guard<std::mutex> lk(mLock);
    if (!mConfigured || mYuvMode || srcFd < 0 || dstFd < 0 || !mSrcBufSize ||
        srcOffset > srcSize || mSrcBufSize > srcSize - srcOffset ||
        dstSize < mOutputBufSize || (!mSecureContext && !dstVaddr)) {
        return false;
    }

    // Map the allocation from its base. Offset the surface exactly once, on
    // both CPU and GPU, and unmap the original address returned by C2D.
    const uint32_t mapBytes = srcOffset + mSrcBufSize;

    void* uva = nullptr;
    if (!mSecureContext) {
        uva = ::mmap(nullptr, mapBytes, PROT_READ | PROT_WRITE, MAP_SHARED, srcFd, 0);
        if (uva == MAP_FAILED) {
            uva = ::mmap(nullptr, mapBytes, PROT_READ, MAP_SHARED, srcFd, 0);
        }
        if (uva == MAP_FAILED) {
            OPENC2_ERROR("mmap(srcFd=%d, size=%u) failed: %s", srcFd, srcSize, std::strerror(errno));
            return false;
        }
    }

    bool ok = false;
#ifndef OPENC2_MAINLINE
    if (mUsingGpuC2d) {
        const uint32_t secFlag = mSecureContext ? kC2dSurfaceProtected : 0u;
        void* srcGpuAddr = nullptr;
        void* dstGpuAddr = nullptr;

        // Secure path maps GPU address without a CPU host pointer (hostptr=nullptr)
        C2D_STATUS st = measure(&Timings::mapNs, c2d().mapAddr, srcFd, uva,
                                mapBytes, 0, KGSL_USER_MEM_TYPE_ION, &srcGpuAddr);
        if (st == C2D_STATUS_OK && srcGpuAddr) {
            mSrcRgbDef.buffer = uva ? static_cast<uint8_t*>(uva) + srcOffset : nullptr;
            mSrcRgbDef.phys = static_cast<uint8_t*>(srcGpuAddr) + srcOffset;
            st = c2d().updateSurface(
                mSrcSurface, C2D_SOURCE,
                static_cast<C2D_SURFACE_TYPE>(C2D_SURFACE_RGB_HOST | C2D_SURFACE_WITH_PHYS | secFlag),
                &mSrcRgbDef);

            if (st == C2D_STATUS_OK) {
                void* const dstCpuBase = mSecureContext ? nullptr : dstVaddr;
                uint64_t dstInode = 0;
                struct stat dstStat {};
                if (!mSecureContext && ::fstat(dstFd, &dstStat) == 0) {
                    dstInode = static_cast<uint64_t>(dstStat.st_ino);
                }
                bool cachedDst = false;
                if (dstInode != 0) {
                    auto it = mDstGpuMaps.find(dstInode);
                    if (it != mDstGpuMaps.end()) {
                        if (it->second.device == static_cast<uint64_t>(dstStat.st_dev) &&
                            it->second.size == mOutputBufSize && it->second.vaddr == dstCpuBase &&
                            it->second.gpuAddr) {
                            dstGpuAddr = it->second.gpuAddr;
                            cachedDst = true;
                            if (timings) timings->dstCacheHit = true;
                        } else {
                            OPENC2_DLOG(C2d, "dst GPU map mismatch ino=%llu, remapping",
                                        static_cast<unsigned long long>(dstInode));
                            if (it->second.gpuAddr) {
                                measure(&Timings::unmapNs, c2d().unMapAddr, it->second.gpuAddr);
                            }
                            mDstGpuMaps.erase(it);
                        }
                    }
                }
                if (!cachedDst) {
                    st = measure(&Timings::mapNs, c2d().mapAddr, dstFd, dstCpuBase,
                                 mOutputBufSize, 0, KGSL_USER_MEM_TYPE_ION, &dstGpuAddr);
                    if (st == C2D_STATUS_OK && dstGpuAddr && dstInode != 0) {
                        if (mDstGpuMaps.size() >= 16u) {
                            OPENC2_DLOG(C2d, "dst GPU map cap reached (%zu), clearing",
                                        mDstGpuMaps.size());
                            clearDstGpuMapsLocked();
                        }
                        mDstGpuMaps.emplace(
                            dstInode, CachedGpuMap{static_cast<uint64_t>(dstStat.st_dev),
                                                   mOutputBufSize, dstCpuBase, dstGpuAddr});
                        OPENC2_DLOG(C2d, "dst GPU map cached ino=%llu size=%u entries=%zu",
                                    static_cast<unsigned long long>(dstInode), mOutputBufSize,
                                    mDstGpuMaps.size());
                        cachedDst = true;
                    }
                }
                if (st == C2D_STATUS_OK && dstGpuAddr) {
                    auto* dstCpu = static_cast<uint8_t*>(dstCpuBase);
                    auto* dstGpu = static_cast<uint8_t*>(dstGpuAddr);
                    mDstYuvDef.plane0 = dstCpu;
                    mDstYuvDef.phys0 = dstGpu;
                    mDstYuvDef.plane1 = dstCpu ? (dstCpu + mDstYSize) : nullptr;
                    mDstYuvDef.phys1 = dstGpu + mDstYSize;
                    if (mDstPlane2Offset > 0) {
                        mDstYuvDef.plane2 = dstCpu ? (dstCpu + mDstPlane2Offset) : nullptr;
                        mDstYuvDef.phys2 = dstGpu + mDstPlane2Offset;
                    } else {
                        mDstYuvDef.plane2 = nullptr;
                        mDstYuvDef.phys2 = nullptr;
                    }
                    st = c2d().updateSurface(
                        mDstSurface, C2D_TARGET,
                        static_cast<C2D_SURFACE_TYPE>(C2D_SURFACE_YUV_HOST | C2D_SURFACE_WITH_PHYS | secFlag),
                        &mDstYuvDef);

                    if (st == C2D_STATUS_OK) {
                        mBlit.surface_id = mSrcSurface;
                        const auto targetCfg = static_cast<C2D_TARGET_CONFIG>(mRotation | mMirror);
                        st = c2d().draw(mDstSurface, targetCfg, nullptr, 0, 0, &mBlit, 1);
                        if (st == C2D_STATUS_OK) {
                            st = measure(&Timings::finishNs, c2d().finish, mDstSurface);
                        }
                        ok = (st == C2D_STATUS_OK);
                        if (!ok) {
                            OPENC2_ERROR("c2dDraw failed (status=%d)", static_cast<int>(st));
                        }
                    } else {
                        OPENC2_ERROR("c2dUpdateSurface(dst) failed (status=%d)", static_cast<int>(st));
                    }
                    if (cachedDst && !ok) {
                        mDstGpuMaps.erase(dstInode);
                    }
                    if (!cachedDst || !ok) {
                        measure(&Timings::unmapNs, c2d().unMapAddr, dstGpuAddr);
                    }
                } else {
                    OPENC2_ERROR("c2dMapAddr(dstFd=%d len=%u) failed (status=%d)",
                          dstFd, mOutputBufSize, static_cast<int>(st));
                }
            } else {
                OPENC2_ERROR("c2dUpdateSurface(src) failed (status=%d)", static_cast<int>(st));
            }
            measure(&Timings::unmapNs, c2d().unMapAddr, srcGpuAddr);
        } else {
            OPENC2_ERROR("c2dMapAddr(srcFd=%d len=%u) failed (status=%d)",
                  srcFd, srcSize, static_cast<int>(st));
        }
    } else
#endif  // !OPENC2_MAINLINE
    if (uva && OpenC2Alloc::beginRead(srcFd)) {
        ConvertLinearRgbaToVenusNv12Cpu(
            static_cast<const uint8_t*>(uva) + srcOffset, mSrcStridePixels,
            static_cast<uint8_t*>(dstVaddr), mWidth, mHeight, mFullRange, mOutputMode);
        ok = OpenC2Alloc::endRead(srcFd);
    }

    if (uva) {
        ::munmap(uva, mapBytes);
    }
    return ok;
}

bool OpenC2C2d::convertYuv(int srcFd, uint32_t srcSize,
                           int dstFd, void* dstVaddr, uint32_t dstSize) {
    std::lock_guard<std::mutex> lk(mLock);
    const uint32_t minSrcSize = (mSrcBufSize > 0) ? mSrcBufSize : mOutputBufSize;
    if (!mConfigured || !mYuvMode || srcFd < 0 || dstFd < 0 ||
        srcSize < minSrcSize || dstSize < mOutputBufSize) {
        return false;
    }

    void* srcUva = nullptr;
    void* dstUva = dstVaddr;
    bool unmapDst = false;
    if (!mSecureContext) {
        srcUva = ::mmap(nullptr, srcSize, PROT_READ | PROT_WRITE, MAP_SHARED, srcFd, 0);
        if (srcUva == MAP_FAILED) {
            srcUva = ::mmap(nullptr, srcSize, PROT_READ, MAP_SHARED, srcFd, 0);
        }
        if (srcUva == MAP_FAILED) {
            OPENC2_ERROR("mmap(srcFd=%d, size=%u) failed: %s", srcFd, srcSize, std::strerror(errno));
            return false;
        }
        if (!dstUva) {
            dstUva = ::mmap(nullptr, dstSize, PROT_READ | PROT_WRITE, MAP_SHARED, dstFd, 0);
            if (dstUva == MAP_FAILED) {
                ::munmap(srcUva, srcSize);
                OPENC2_ERROR("mmap(dstFd=%d, size=%u) failed: %s", dstFd, dstSize, std::strerror(errno));
                return false;
            }
            unmapDst = true;
        }
    }

    bool ok = false;
#ifndef OPENC2_MAINLINE
    if (mUsingGpuC2d) {
        const uint32_t secFlag = mSecureContext ? kC2dSurfaceProtected : 0u;
        const auto yuvUpdateType = static_cast<C2D_SURFACE_TYPE>(
            C2D_SURFACE_YUV_HOST | C2D_SURFACE_WITH_PHYS | secFlag);
        void* srcGpuAddr = nullptr;
        void* dstGpuAddr = nullptr;

        C2D_STATUS st = c2d().mapAddr(srcFd, mSecureContext ? nullptr : srcUva, minSrcSize, 0,
                                     KGSL_USER_MEM_TYPE_ION, &srcGpuAddr);
        if (st == C2D_STATUS_OK && srcGpuAddr) {
            auto* srcCpu = mSecureContext ? nullptr : static_cast<uint8_t*>(srcUva);
            auto* srcGpu = static_cast<uint8_t*>(srcGpuAddr);
            mSrcYuvDef.plane0 = srcCpu;
            mSrcYuvDef.phys0 = srcGpu;
            mSrcYuvDef.plane1 = srcCpu ? (srcCpu + mSrcYSize) : nullptr;
            mSrcYuvDef.phys1 = srcGpu + mSrcYSize;
            st = c2d().updateSurface(mSrcSurface, C2D_SOURCE, yuvUpdateType, &mSrcYuvDef);

            if (st == C2D_STATUS_OK) {
                st = c2d().mapAddr(dstFd, mSecureContext ? nullptr : dstUva, mOutputBufSize, 0,
                                  KGSL_USER_MEM_TYPE_ION, &dstGpuAddr);
                if (st == C2D_STATUS_OK && dstGpuAddr) {
                    auto* dstCpu = mSecureContext ? nullptr : static_cast<uint8_t*>(dstUva);
                    auto* dstGpu = static_cast<uint8_t*>(dstGpuAddr);
                    mDstYuvDef.plane0 = dstCpu;
                    mDstYuvDef.phys0 = dstGpu;
                    mDstYuvDef.plane1 = dstCpu ? (dstCpu + mDstYSize) : nullptr;
                    mDstYuvDef.phys1 = dstGpu + mDstYSize;
                    st = c2d().updateSurface(mDstSurface, C2D_TARGET, yuvUpdateType, &mDstYuvDef);

                    if (st == C2D_STATUS_OK) {
                        mBlit.surface_id = mSrcSurface;
                        st = c2d().draw(mDstSurface, C2D_TARGET_ROTATE_0, nullptr, 0, 0, &mBlit, 1);
                        if (st == C2D_STATUS_OK) st = c2d().finish(mDstSurface);
                        ok = (st == C2D_STATUS_OK);
                        if (!ok) {
                            OPENC2_ERROR("c2dDraw(YUV) failed (status=%d)", static_cast<int>(st));
                        }
                    } else {
                        OPENC2_ERROR("c2dUpdateSurface(dst YUV) failed (status=%d)", static_cast<int>(st));
                    }
                    c2d().unMapAddr(dstGpuAddr);
                } else {
                    OPENC2_ERROR("c2dMapAddr(dstFd=%d len=%u) failed (status=%d)",
                          dstFd, mOutputBufSize, static_cast<int>(st));
                }
            } else {
                OPENC2_ERROR("c2dUpdateSurface(src YUV) failed (status=%d)", static_cast<int>(st));
            }
            c2d().unMapAddr(srcGpuAddr);
        } else {
            OPENC2_ERROR("c2dMapAddr(srcFd=%d len=%u) failed (status=%d)",
                  srcFd, minSrcSize, static_cast<int>(st));
        }
    } else
#endif  // !OPENC2_MAINLINE
    if (srcUva && dstUva && OpenC2Alloc::beginRead(srcFd)) {
        const bool dstSynced = !unmapDst || OpenC2Alloc::beginWrite(dstFd);
        if (dstSynced) {
            if (mInterlaced) {
                ok = DeinterlaceVenusNv12Cpu(static_cast<const uint8_t*>(srcUva),
                                             static_cast<uint8_t*>(dstUva),
                                             mWidth, mHeight);
            } else {
                std::memcpy(dstUva, srcUva, mOutputBufSize);
                ok = true;
            }
            if (unmapDst) {
                ok = OpenC2Alloc::endWrite(dstFd) && ok;
            }
        }
        ok = OpenC2Alloc::endRead(srcFd) && ok;
    }

    if (unmapDst && dstUva) {
        ::munmap(dstUva, dstSize);
    }
    if (srcUva) {
        ::munmap(srcUva, srcSize);
    }
    return ok;
}

}  // namespace openc2
