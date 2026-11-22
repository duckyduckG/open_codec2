/*
 * Copyright (C) 2026 Aman <duckyduckg65@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND.
 * See LICENSE for the full license text.
 */

#define LOG_TAG "OpenC2C2d"

#include "OpenC2C2d.h"
#include "OpenC2V4l2.h"

#include <gr_priv_handle.h>
#include <linux/msm_kgsl.h>
#include <linux/videodev2.h>
#include <log/log.h>
#ifdef VIDC_MSMNILE_HEADER
#include <vidc_gen3meta/media/msm_media_info.h>
#include <vidc_gen3meta/media/msm_vidc_utils.h>
#else
#include <vidc/media/msm_media_info.h>
#include <vidc/media/msm_vidc_utils.h>
#endif
#include <sys/mman.h>

#include <algorithm>
#include <cerrno>
#include <cstring>

namespace openc2 {

namespace {

static uint32_t CalcDstStride(OpenC2C2d::OutputMode mode, uint32_t width) {
    switch (mode) {
        case OpenC2C2d::OutputMode::NV12_512:
            return VENUS_Y_STRIDE(COLOR_FMT_NV12_512, width);
        case OpenC2C2d::OutputMode::NV12_128M:
            return VENUS_Y_STRIDE(COLOR_FMT_NV12, width);
        case OpenC2C2d::OutputMode::NV12_UBWC:
        default:
            return VENUS_Y_STRIDE(COLOR_FMT_NV12_UBWC, width);
    }
}

static uint32_t CalcDstYSize(OpenC2C2d::OutputMode mode, uint32_t width, uint32_t height) {
    switch (mode) {
        case OpenC2C2d::OutputMode::NV12_512:
            return VENUS_Y_STRIDE(COLOR_FMT_NV12_512, width) *
                   VENUS_Y_SCANLINES(COLOR_FMT_NV12_512, height);
        case OpenC2C2d::OutputMode::NV12_128M:
            return VENUS_Y_STRIDE(COLOR_FMT_NV12, width) *
                   VENUS_Y_SCANLINES(COLOR_FMT_NV12, height);
        case OpenC2C2d::OutputMode::NV12_UBWC:
        default:
            // Venus UBWC Y plane and Y metadata are always 4KB-aligned in hardware
            // (matches SZ_4K in msm_media_info.h; avoids PAGE_SIZE which is undefined on arm64).
            return MSM_MEDIA_ALIGN(VENUS_Y_STRIDE(COLOR_FMT_NV12_UBWC, width) *
                                       VENUS_Y_SCANLINES(COLOR_FMT_NV12_UBWC, height),
                                   4096u) +
                   MSM_MEDIA_ALIGN(VENUS_Y_META_STRIDE(COLOR_FMT_NV12_UBWC, width) *
                                       VENUS_Y_META_SCANLINES(COLOR_FMT_NV12_UBWC, height),
                                   4096u);
    }
}

static uint32_t CalcDstSize(OpenC2C2d::OutputMode mode, uint32_t width, uint32_t height) {
    switch (mode) {
        case OpenC2C2d::OutputMode::NV12_512:
            return VENUS_BUFFER_SIZE(COLOR_FMT_NV12_512, width, height);
        case OpenC2C2d::OutputMode::NV12_128M:
            return VENUS_BUFFER_SIZE(COLOR_FMT_NV12, width, height);
        case OpenC2C2d::OutputMode::NV12_UBWC:
        default:
            return VENUS_BUFFER_SIZE(COLOR_FMT_NV12_UBWC, width, height);
    }
}

// Fast integer BT.601 RGBA_8888 -> Venus linear NV12 fallback
// Used ONLY for non-UBWC RGBA_8888 if GPU C2D surface setup fails.
static void ConvertLinearRgbaToVenusNv12Cpu(const uint8_t* rgba, uint32_t srcStridePx,
                                            uint8_t* nv12, uint32_t width, uint32_t height,
                                            bool fullRange) {
    const uint32_t dstStride = VENUS_Y_STRIDE(COLOR_FMT_NV12, width);
    const uint32_t dstScanlines = VENUS_Y_SCANLINES(COLOR_FMT_NV12, height);
    uint8_t* yPlane = nv12;
    uint8_t* uvPlane = nv12 + static_cast<size_t>(dstStride) * dstScanlines;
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
    // C2D rotates counter-clockwise whereas Android rotates clockwise (swap 90 <-> 270).
    static constexpr int32_t kRotate90 = 90;
    static constexpr int32_t kRotate180 = 180;
    static constexpr int32_t kRotate270 = 270;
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
}

void OpenC2C2d::clearSurfacesLocked() {
    if (mSrcSurface) {
        ::c2dDestroySurface(mSrcSurface);
        mSrcSurface = 0;
    }
    if (mDstSurface) {
        ::c2dDestroySurface(mDstSurface);
        mDstSurface = 0;
    }
    std::memset(&mSrcRgbDef, 0, sizeof(mSrcRgbDef));
    std::memset(&mSrcYuvDef, 0, sizeof(mSrcYuvDef));
    std::memset(&mDstYuvDef, 0, sizeof(mDstYuvDef));
    std::memset(&mBlit, 0, sizeof(mBlit));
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
    mRotation = C2D_TARGET_ROTATE_0;
    mV4l2OutFmt = 0;
    mSrcBufSize = 0;
    mOutputBufSize = 0;
    mSrcYSize = 0;
    mDstYSize = 0;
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
    const uint32_t stride = VENUS_Y_STRIDE(COLOR_FMT_NV12, width);
    const uint32_t scanlines = VENUS_Y_SCANLINES(COLOR_FMT_NV12, height);
    const size_t yPlaneBytes = static_cast<size_t>(stride) * scanlines;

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

    const uint32_t stride = CalcDstStride(OutputMode::NV12_128M, width);
    const uint32_t bufSize = CalcDstSize(OutputMode::NV12_128M, width, height);
    const uint32_t ySize = CalcDstYSize(OutputMode::NV12_128M, width, height);

    static constexpr uint32_t kC2dSurfaceProtected = (1u << 5);  // Protected/secure surface flag
    const uint32_t secFlag = mSecureContext ? kC2dSurfaceProtected : 0u;
    const auto yuvSurfType = static_cast<C2D_SURFACE_TYPE>(
        C2D_SURFACE_YUV_HOST | C2D_SURFACE_WITH_PHYS | C2D_SURFACE_WITH_PHYS_DUMMY | secFlag);

    // Configure C2D surface parameters for
    // Venus NV12 (0x7fa30c04) -> Venus NV12 deinterlace.
    mSrcYuvDef.format = C2D_COLOR_FORMAT_420_NV12;
    mSrcYuvDef.width = width;
    mSrcYuvDef.height = height;
    mSrcYuvDef.plane0 = reinterpret_cast<void*>(0xaaaaaaaa);
    mSrcYuvDef.phys0 = reinterpret_cast<void*>(0xaaaaaaaa);
    mSrcYuvDef.stride0 = static_cast<int32>(stride);
    mSrcYuvDef.plane1 = reinterpret_cast<void*>(0xaaaaaaaa);
    mSrcYuvDef.phys1 = reinterpret_cast<void*>(0xaaaaaaaa);
    mSrcYuvDef.stride1 = static_cast<int32>(stride);
    mSrcYuvDef.plane2 = nullptr;
    mSrcYuvDef.phys2 = nullptr;
    mSrcYuvDef.stride2 = static_cast<int32>(stride);

    mDstYuvDef = mSrcYuvDef;

    C2D_STATUS srcSt = ::c2dCreateSurface(&mSrcSurface, C2D_SOURCE, yuvSurfType, &mSrcYuvDef);
    C2D_STATUS dstSt = C2D_STATUS_NOT_SUPPORTED;
    if (srcSt == C2D_STATUS_OK) {
        dstSt = ::c2dCreateSurface(&mDstSurface, C2D_TARGET, yuvSurfType, &mDstYuvDef);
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
        mOutputMode = OutputMode::NV12_128M;
        mV4l2OutFmt = V4L2_PIX_FMT_NV12;
        mSrcBufSize = bufSize;
        mOutputBufSize = bufSize;
        mSrcYSize = ySize;
        mDstYSize = ySize;

        ALOGD("C2D GPU YUV configured: NV12 %ux%u interlaced=%d secure=%d outSize=%u",
              width, height, interlaced ? 1 : 0, mSecureContext ? 1 : 0, mOutputBufSize);
        return true;
    }

    ALOGW("Direct libC2D2 YUV surface creation failed (srcSt=%d dstSt=%d %ux%u)",
          static_cast<int>(srcSt), static_cast<int>(dstSt), width, height);
    clearSurfacesLocked();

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
        mOutputMode = OutputMode::NV12_128M;
        mV4l2OutFmt = V4L2_PIX_FMT_NV12;
        mSrcBufSize = bufSize;
        mOutputBufSize = bufSize;
        mSrcYSize = ySize;
        mDstYSize = ySize;
        ALOGW("Falling back to CPU bob-deinterlace: NV12 %ux%u outSize=%u",
              width, height, mOutputBufSize);
        return true;
    }

    mConfigured = false;
    return false;
}

bool OpenC2C2d::configureUbwcNv12ToLinearNv12(uint32_t width, uint32_t height, bool interlaced) {
    if (width == 0 || height == 0) return false;
    std::lock_guard<std::mutex> lk(mLock);

    clearSurfacesLocked();

    // Matches msm_media_info.h (interlaced UBWC stores two stacked (height+1)>>1 fields)
    // and C2D interlaced surface configuration.
    const uint32_t srcH = interlaced ? ((height + 1u) >> 1) : height;
    const uint32_t srcStride = VENUS_Y_STRIDE(COLOR_FMT_NV12_UBWC, width);
    const uint32_t srcYSize =
        MSM_MEDIA_ALIGN(srcStride * VENUS_Y_SCANLINES(COLOR_FMT_NV12_UBWC, srcH), 4096u) +
        MSM_MEDIA_ALIGN(VENUS_Y_META_STRIDE(COLOR_FMT_NV12_UBWC, width) *
                            VENUS_Y_META_SCANLINES(COLOR_FMT_NV12_UBWC, srcH),
                        4096u);
    const uint32_t srcBufSize = VENUS_BUFFER_SIZE_USED(
        COLOR_FMT_NV12_UBWC, width, height, interlaced ? 1u : 0u);

    const uint32_t dstStride = CalcDstStride(OutputMode::NV12_128M, width);
    const uint32_t dstBufSize = CalcDstSize(OutputMode::NV12_128M, width, height);
    const uint32_t dstYSize = CalcDstYSize(OutputMode::NV12_128M, width, height);

    static constexpr uint32_t kC2dSurfaceProtected = (1u << 5);
    const uint32_t secFlag = mSecureContext ? kC2dSurfaceProtected : 0u;
    const auto yuvSurfType = static_cast<C2D_SURFACE_TYPE>(
        C2D_SURFACE_YUV_HOST | C2D_SURFACE_WITH_PHYS | C2D_SURFACE_WITH_PHYS_DUMMY | secFlag);

    mSrcYuvDef.format = C2D_COLOR_FORMAT_420_NV12 | C2D_FORMAT_UBWC_COMPRESSED;
    mSrcYuvDef.width = width;
    mSrcYuvDef.height = srcH;
    mSrcYuvDef.plane0 = reinterpret_cast<void*>(0xaaaaaaaa);
    mSrcYuvDef.phys0 = reinterpret_cast<void*>(0xaaaaaaaa);
    mSrcYuvDef.stride0 = static_cast<int32>(srcStride);
    mSrcYuvDef.plane1 = reinterpret_cast<void*>(0xaaaaaaaa);
    mSrcYuvDef.phys1 = reinterpret_cast<void*>(0xaaaaaaaa);
    mSrcYuvDef.stride1 = static_cast<int32>(srcStride);
    mSrcYuvDef.plane2 = nullptr;
    mSrcYuvDef.phys2 = nullptr;
    mSrcYuvDef.stride2 = static_cast<int32>(srcStride);

    mDstYuvDef.format = C2D_COLOR_FORMAT_420_NV12;
    mDstYuvDef.width = width;
    mDstYuvDef.height = height;
    mDstYuvDef.plane0 = reinterpret_cast<void*>(0xaaaaaaaa);
    mDstYuvDef.phys0 = reinterpret_cast<void*>(0xaaaaaaaa);
    mDstYuvDef.stride0 = static_cast<int32>(dstStride);
    mDstYuvDef.plane1 = reinterpret_cast<void*>(0xaaaaaaaa);
    mDstYuvDef.phys1 = reinterpret_cast<void*>(0xaaaaaaaa);
    mDstYuvDef.stride1 = static_cast<int32>(dstStride);
    mDstYuvDef.plane2 = nullptr;
    mDstYuvDef.phys2 = nullptr;
    mDstYuvDef.stride2 = static_cast<int32>(dstStride);

    C2D_STATUS srcSt = ::c2dCreateSurface(&mSrcSurface, C2D_SOURCE, yuvSurfType, &mSrcYuvDef);
    C2D_STATUS dstSt = C2D_STATUS_NOT_SUPPORTED;
    if (srcSt == C2D_STATUS_OK) {
        dstSt = ::c2dCreateSurface(&mDstSurface, C2D_TARGET, yuvSurfType, &mDstYuvDef);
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
        mOutputMode = OutputMode::NV12_128M;
        mV4l2OutFmt = V4L2_PIX_FMT_NV12;
        mSrcBufSize = srcBufSize;
        mOutputBufSize = dstBufSize;
        mSrcYSize = srcYSize;
        mDstYSize = dstYSize;

        ALOGD("C2D GPU UBWC->NV12 configured: %ux%u (srcH=%u interlaced=%d srcSize=%u dstSize=%u)",
              width, height, srcH, interlaced ? 1 : 0, mSrcBufSize, mOutputBufSize);
        return true;
    }

    ALOGW("Direct libC2D2 UBWC->NV12 surface creation failed (srcSt=%d dstSt=%d %ux%u)",
          static_cast<int>(srcSt), static_cast<int>(dstSt), width, height);
    clearSurfacesLocked();
    mConfigured = false;
    return false;
}

bool OpenC2C2d::needsReconfig(uint32_t width, uint32_t height,
                             uint32_t srcStridePixels, int32_t privateHandleFlags) const {
    std::lock_guard<std::mutex> lk(mLock);
    if (!mConfigured || mYuvMode) return true;
    const int32_t ubwcMask = private_handle_t::PRIV_FLAGS_UBWC_ALIGNED |
                             private_handle_t::PRIV_FLAGS_UBWC_ALIGNED_PI;
    const bool isUbwcSrc = (privateHandleFlags & ubwcMask) != 0;
    const uint32_t effStridePx = isUbwcSrc
        ? (VENUS_RGB_STRIDE(COLOR_FMT_RGBA8888_UBWC, width) / 4u)
        : ((srcStridePixels >= width)
               ? srcStridePixels
               : (VENUS_RGB_STRIDE(COLOR_FMT_RGBA8888, width) / 4u));
    return mWidth != width || mHeight != height ||
           mSrcStridePixels != effStridePx ||
           (mFlags & ubwcMask) != (privateHandleFlags & ubwcMask);
}

bool OpenC2C2d::configureRgbaToYuv(uint32_t width, uint32_t height,
                                  uint32_t srcStridePixels, int32_t privateHandleFlags,
                                  OutputMode preferredOutput, bool fullRange) {
    if (width == 0 || height == 0) return false;
    std::lock_guard<std::mutex> lk(mLock);

    clearSurfacesLocked();

    const int32_t ubwcMask = private_handle_t::PRIV_FLAGS_UBWC_ALIGNED |
                             private_handle_t::PRIV_FLAGS_UBWC_ALIGNED_PI;
    const bool isUbwcSrc = (privateHandleFlags & ubwcMask) != 0;
    const int32_t effectiveFlags =
        privateHandleFlags | (fullRange ? private_handle_t::PRIV_FLAGS_ITU_R_601_FR : 0);

    // Calculate C2D surface stride (256-byte aligned for UBWC):
    // - RGBA_8888_UBWC always uses 256-byte aligned VENUS_RGB_STRIDE(COLOR_FMT_RGBA8888_UBWC, w),
    //   never raw gralloc pixel stride (which may only be 16/32-px aligned).
    // - Linear RGBA_8888 uses gralloc pixel stride when provided, else VENUS_RGB_STRIDE.
    const uint32_t rgbStrideBytes = isUbwcSrc
        ? VENUS_RGB_STRIDE(COLOR_FMT_RGBA8888_UBWC, width)
        : ((srcStridePixels >= width)
               ? (srcStridePixels * 4u)
               : VENUS_RGB_STRIDE(COLOR_FMT_RGBA8888, width));
    const uint32_t stridePx = rgbStrideBytes / 4u;

    uint32_t dstW = width;
    uint32_t dstH = height;
    if (mRotation == C2D_TARGET_ROTATE_90 || mRotation == C2D_TARGET_ROTATE_270) {
        std::swap(dstW, dstH);
    }

    uint32_t v4l2Fmt = V4L2_PIX_FMT_NV12_UBWC;
    uint32_t c2dDstFmt = C2D_COLOR_FORMAT_420_NV12 | C2D_FORMAT_UBWC_COMPRESSED;
    switch (preferredOutput) {
        case OutputMode::NV12_512:
            v4l2Fmt = V4L2_PIX_FMT_NV12_512;
            c2dDstFmt = C2D_COLOR_FORMAT_420_NV12;
            break;
        case OutputMode::NV12_128M:
            v4l2Fmt = V4L2_PIX_FMT_NV12;
            c2dDstFmt = C2D_COLOR_FORMAT_420_NV12;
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

    const uint32_t dstStride = CalcDstStride(preferredOutput, dstW);
    const uint32_t dstSize = CalcDstSize(preferredOutput, dstW, dstH);
    const uint32_t dstYSize = CalcDstYSize(preferredOutput, dstW, dstH);

    // 1. Source RGBA_8888 surface definition
    mSrcRgbDef.format = C2D_COLOR_FORMAT_8888_RGBA |
                        C2D_FORMAT_SWAP_ENDIANNESS |
                        C2D_FORMAT_PREMULTIPLIED;
    if (isUbwcSrc) {
        mSrcRgbDef.format |= C2D_FORMAT_UBWC_COMPRESSED;
    }
    mSrcRgbDef.width = width;
    mSrcRgbDef.height = height;
    mSrcRgbDef.buffer = reinterpret_cast<void*>(0xaaaaaaaa);
    mSrcRgbDef.phys = reinterpret_cast<void*>(0xaaaaaaaa);
    mSrcRgbDef.stride = static_cast<int32>(stridePx * 4u);

    static constexpr uint32_t kC2dSurfaceProtected = (1u << 5);  // Protected/secure surface flag
    const uint32_t secFlag = mSecureContext ? kC2dSurfaceProtected : 0u;

    C2D_STATUS srcSt = ::c2dCreateSurface(
        &mSrcSurface, C2D_SOURCE,
        static_cast<C2D_SURFACE_TYPE>(C2D_SURFACE_RGB_HOST |
                                      C2D_SURFACE_WITH_PHYS |
                                      C2D_SURFACE_WITH_PHYS_DUMMY |
                                      secFlag),
        &mSrcRgbDef);

    // 2. Destination Venus NV12/NV12_UBWC surface definition
    mDstYuvDef.format = c2dDstFmt;
    mDstYuvDef.width = dstW;
    mDstYuvDef.height = dstH;
    mDstYuvDef.plane0 = reinterpret_cast<void*>(0xaaaaaaaa);
    mDstYuvDef.phys0 = reinterpret_cast<void*>(0xaaaaaaaa);
    mDstYuvDef.stride0 = static_cast<int32>(dstStride);
    mDstYuvDef.plane1 = reinterpret_cast<void*>(0xaaaaaaaa);
    mDstYuvDef.phys1 = reinterpret_cast<void*>(0xaaaaaaaa);
    mDstYuvDef.stride1 = static_cast<int32>(dstStride);
    mDstYuvDef.plane2 = nullptr;
    mDstYuvDef.phys2 = nullptr;
    mDstYuvDef.stride2 = static_cast<int32>(dstStride);

    C2D_STATUS dstSt = C2D_STATUS_NOT_SUPPORTED;
    if (srcSt == C2D_STATUS_OK) {
        dstSt = ::c2dCreateSurface(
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
        mFlags = effectiveFlags;
        mFullRange = fullRange;
        mOutputMode = preferredOutput;
        mV4l2OutFmt = v4l2Fmt;
        mOutputBufSize = dstSize;
        mDstYSize = dstYSize;

        ALOGD("C2D GPU CSC configured: RGBA_8888(ubwc=%d stride=%u) %ux%u -> %ux%u v4l2Fmt=%s(0x%x) outSize=%u",
              isUbwcSrc ? 1 : 0, stridePx, width, height, dstW, dstH,
              V4l2Device::V4l2PixFmtName(mV4l2OutFmt), mV4l2OutFmt, mOutputBufSize);
        return true;
    }

    ALOGW("Direct libC2D2 surface creation failed (srcSt=%d dstSt=%d ubwc=%d %ux%u)",
          static_cast<int>(srcSt), static_cast<int>(dstSt), isUbwcSrc ? 1 : 0, width, height);
    clearSurfacesLocked();

    // Fallback for linear non-secure RGBA_8888 only (UBWC & secure require GPU C2D hardware)
    if (!isUbwcSrc && !mSecureContext && mRotation == C2D_TARGET_ROTATE_0) {
        mConfigured = true;
        mUsingGpuC2d = false;
        mYuvMode = false;
        mInterlaced = false;
        mWidth = width;
        mHeight = height;
        mDstWidth = width;
        mDstHeight = height;
        mSrcStridePixels = stridePx;
        mFlags = effectiveFlags;
        mFullRange = fullRange;
        mOutputMode = OutputMode::NV12_128M;
        mV4l2OutFmt = V4L2_PIX_FMT_NV12;
        mOutputBufSize = CalcDstSize(OutputMode::NV12_128M, width, height);
        mDstYSize = CalcDstYSize(OutputMode::NV12_128M, width, height);
        ALOGW("Falling back to CPU BT.601 CSC: linear RGBA_8888 %ux%u -> NV12 outSize=%u",
              width, height, mOutputBufSize);
        return true;
    }

    mConfigured = false;
    return false;
}

bool OpenC2C2d::convert(int srcFd, uint32_t srcSize,
                       int dstFd, void* dstVaddr, uint32_t dstSize) {
    std::lock_guard<std::mutex> lk(mLock);
    if (!mConfigured || srcFd < 0 || dstFd < 0 || srcSize == 0 ||
        dstSize < mOutputBufSize || (!mSecureContext && !dstVaddr)) {
        return false;
    }

    if (!mUsingGpuC2d &&
        (mSrcStridePixels < mWidth || uint64_t{mSrcStridePixels} * mHeight > srcSize / 4u)) {
        return false;
    }

    void* uva = nullptr;
    if (!mSecureContext) {
        uva = ::mmap(nullptr, srcSize, PROT_READ | PROT_WRITE, MAP_SHARED, srcFd, 0);
        if (uva == MAP_FAILED) {
            uva = ::mmap(nullptr, srcSize, PROT_READ, MAP_SHARED, srcFd, 0);
        }
        if (uva == MAP_FAILED) {
            ALOGE("mmap(srcFd=%d, size=%u) failed: %s", srcFd, srcSize, std::strerror(errno));
            return false;
        }
    }

    bool ok = false;
    if (mUsingGpuC2d) {
        static constexpr uint32_t kC2dSurfaceProtected = (1u << 5);  // 0x20
        const uint32_t secFlag = mSecureContext ? kC2dSurfaceProtected : 0u;
        void* srcGpuAddr = nullptr;
        void* dstGpuAddr = nullptr;

        // Secure path maps GPU address without a CPU host pointer (hostptr=nullptr)
        C2D_STATUS st = ::c2dMapAddr(srcFd, mSecureContext ? nullptr : uva, srcSize, 0,
                                     KGSL_USER_MEM_TYPE_ION, &srcGpuAddr);
        if (st == C2D_STATUS_OK && srcGpuAddr) {
            mSrcRgbDef.buffer = mSecureContext ? nullptr : uva;
            mSrcRgbDef.phys = srcGpuAddr;
            st = ::c2dUpdateSurface(
                mSrcSurface, C2D_SOURCE,
                static_cast<C2D_SURFACE_TYPE>(C2D_SURFACE_RGB_HOST | C2D_SURFACE_WITH_PHYS | secFlag),
                &mSrcRgbDef);

            if (st == C2D_STATUS_OK) {
                st = ::c2dMapAddr(dstFd, mSecureContext ? nullptr : dstVaddr, mOutputBufSize, 0,
                                  KGSL_USER_MEM_TYPE_ION, &dstGpuAddr);
                if (st == C2D_STATUS_OK && dstGpuAddr) {
                    auto* dstCpu = mSecureContext ? nullptr : static_cast<uint8_t*>(dstVaddr);
                    auto* dstGpu = static_cast<uint8_t*>(dstGpuAddr);
                    mDstYuvDef.plane0 = dstCpu;
                    mDstYuvDef.phys0 = dstGpu;
                    mDstYuvDef.plane1 = dstCpu ? (dstCpu + mDstYSize) : nullptr;
                    mDstYuvDef.phys1 = dstGpu + mDstYSize;
                    st = ::c2dUpdateSurface(
                        mDstSurface, C2D_TARGET,
                        static_cast<C2D_SURFACE_TYPE>(C2D_SURFACE_YUV_HOST | C2D_SURFACE_WITH_PHYS | secFlag),
                        &mDstYuvDef);

                    if (st == C2D_STATUS_OK) {
                        mBlit.surface_id = mSrcSurface;
                        st = ::c2dDraw(mDstSurface, mRotation, nullptr, 0, 0, &mBlit, 1);
                        if (st == C2D_STATUS_OK) st = ::c2dFinish(mDstSurface);
                        ok = (st == C2D_STATUS_OK);
                        if (!ok) {
                            ALOGE("c2dDraw failed (status=%d)", static_cast<int>(st));
                        }
                    } else {
                        ALOGE("c2dUpdateSurface(dst) failed (status=%d)", static_cast<int>(st));
                    }
                    ::c2dUnMapAddr(dstGpuAddr);
                } else {
                    ALOGE("c2dMapAddr(dstFd=%d len=%u) failed (status=%d)",
                          dstFd, mOutputBufSize, static_cast<int>(st));
                }
            } else {
                ALOGE("c2dUpdateSurface(src) failed (status=%d)", static_cast<int>(st));
            }
            ::c2dUnMapAddr(srcGpuAddr);
        } else {
            ALOGE("c2dMapAddr(srcFd=%d len=%u) failed (status=%d)",
                  srcFd, srcSize, static_cast<int>(st));
        }
    } else {
        ConvertLinearRgbaToVenusNv12Cpu(
            static_cast<const uint8_t*>(uva), mSrcStridePixels,
            static_cast<uint8_t*>(dstVaddr), mWidth, mHeight, mFullRange);
        ok = true;
    }

    if (uva) {
        ::munmap(uva, srcSize);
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
            ALOGE("mmap(srcFd=%d, size=%u) failed: %s", srcFd, srcSize, std::strerror(errno));
            return false;
        }
        if (!dstUva) {
            dstUva = ::mmap(nullptr, dstSize, PROT_READ | PROT_WRITE, MAP_SHARED, dstFd, 0);
            if (dstUva == MAP_FAILED) {
                ::munmap(srcUva, srcSize);
                ALOGE("mmap(dstFd=%d, size=%u) failed: %s", dstFd, dstSize, std::strerror(errno));
                return false;
            }
            unmapDst = true;
        }
    }

    bool ok = false;
    if (mUsingGpuC2d) {
        static constexpr uint32_t kC2dSurfaceProtected = (1u << 5);  // 0x20
        const uint32_t secFlag = mSecureContext ? kC2dSurfaceProtected : 0u;
        const auto yuvUpdateType = static_cast<C2D_SURFACE_TYPE>(
            C2D_SURFACE_YUV_HOST | C2D_SURFACE_WITH_PHYS | secFlag);
        void* srcGpuAddr = nullptr;
        void* dstGpuAddr = nullptr;

        C2D_STATUS st = ::c2dMapAddr(srcFd, mSecureContext ? nullptr : srcUva, minSrcSize, 0,
                                     KGSL_USER_MEM_TYPE_ION, &srcGpuAddr);
        if (st == C2D_STATUS_OK && srcGpuAddr) {
            auto* srcCpu = mSecureContext ? nullptr : static_cast<uint8_t*>(srcUva);
            auto* srcGpu = static_cast<uint8_t*>(srcGpuAddr);
            mSrcYuvDef.plane0 = srcCpu;
            mSrcYuvDef.phys0 = srcGpu;
            mSrcYuvDef.plane1 = srcCpu ? (srcCpu + mSrcYSize) : nullptr;
            mSrcYuvDef.phys1 = srcGpu + mSrcYSize;
            st = ::c2dUpdateSurface(mSrcSurface, C2D_SOURCE, yuvUpdateType, &mSrcYuvDef);

            if (st == C2D_STATUS_OK) {
                st = ::c2dMapAddr(dstFd, mSecureContext ? nullptr : dstUva, mOutputBufSize, 0,
                                  KGSL_USER_MEM_TYPE_ION, &dstGpuAddr);
                if (st == C2D_STATUS_OK && dstGpuAddr) {
                    auto* dstCpu = mSecureContext ? nullptr : static_cast<uint8_t*>(dstUva);
                    auto* dstGpu = static_cast<uint8_t*>(dstGpuAddr);
                    mDstYuvDef.plane0 = dstCpu;
                    mDstYuvDef.phys0 = dstGpu;
                    mDstYuvDef.plane1 = dstCpu ? (dstCpu + mDstYSize) : nullptr;
                    mDstYuvDef.phys1 = dstGpu + mDstYSize;
                    st = ::c2dUpdateSurface(mDstSurface, C2D_TARGET, yuvUpdateType, &mDstYuvDef);

                    if (st == C2D_STATUS_OK) {
                        mBlit.surface_id = mSrcSurface;
                        st = ::c2dDraw(mDstSurface, C2D_TARGET_ROTATE_0, nullptr, 0, 0, &mBlit, 1);
                        if (st == C2D_STATUS_OK) st = ::c2dFinish(mDstSurface);
                        ok = (st == C2D_STATUS_OK);
                        if (!ok) {
                            ALOGE("c2dDraw(YUV) failed (status=%d)", static_cast<int>(st));
                        }
                    } else {
                        ALOGE("c2dUpdateSurface(dst YUV) failed (status=%d)", static_cast<int>(st));
                    }
                    ::c2dUnMapAddr(dstGpuAddr);
                } else {
                    ALOGE("c2dMapAddr(dstFd=%d len=%u) failed (status=%d)",
                          dstFd, mOutputBufSize, static_cast<int>(st));
                }
            } else {
                ALOGE("c2dUpdateSurface(src YUV) failed (status=%d)", static_cast<int>(st));
            }
            ::c2dUnMapAddr(srcGpuAddr);
        } else {
            ALOGE("c2dMapAddr(srcFd=%d len=%u) failed (status=%d)",
                  srcFd, minSrcSize, static_cast<int>(st));
        }
    } else if (srcUva && dstUva) {
        if (mInterlaced) {
            ok = DeinterlaceVenusNv12Cpu(static_cast<const uint8_t*>(srcUva),
                                         static_cast<uint8_t*>(dstUva),
                                         mWidth, mHeight);
        } else {
            std::memcpy(dstUva, srcUva, mOutputBufSize);
            ok = true;
        }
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
