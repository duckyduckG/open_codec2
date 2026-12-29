/*
 * Copyright (C) 2026 Aman <duckyduckg65@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND.
 * See LICENSE for the full license text.
 */

#pragma once

// Convert RGB input and read back UBWC video using C2D and the shared plane layouts.

#ifndef OPENC2_MAINLINE
#include <c2d2.h>
#endif
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <unordered_map>

namespace openc2 {

// Includes a CPU BT.601 fallback for linear RGBA_8888 if GPU C2D is unavailable.
class OpenC2C2d {
public:
    static constexpr int32_t kRotate90 = 90;
    static constexpr int32_t kRotate180 = 180;
    static constexpr int32_t kRotate270 = 270;

    enum class OutputMode {
        NV12_UBWC,   // V4L2_PIX_FMT_NV12_UBWC (default video encoder target)
        NV12,        // Platform Venus packing
        Heif,        // HEIC grid target
        TP10_UBWC,   // V4L2_PIX_FMT_NV12_TP10_UBWC (10-bit HDR UBWC target)
        P010,        // V4L2_PIX_FMT_SDE_Y_CBCR_H2V2_P010_VENUS (10-bit linear target)
        NV21,        // V4L2_PIX_FMT_NV21 (semi-planar VU target)
        YV12,        // V4L2_PIX_FMT_YVU420 (3-plane Y/V/U target)
    };

    OpenC2C2d() = default;
    ~OpenC2C2d();

    OpenC2C2d(const OpenC2C2d&) = delete;
    OpenC2C2d& operator=(const OpenC2C2d&) = delete;

    // Optional rotation in clockwise degrees (0, 90, 180, 270); applied when configured.
    void setRotation(int32_t rotationDegrees);
    // Optional hardware C2D mirror (bit 0 = vertical flip, bit 1 = horizontal flip; matches encoder).
    void setMirror(int32_t mirrorMode);

    // Enable/disable secure (protected) C2D context (no CPU mmap; uses C2D protected surface flags).
    void enableSecureContext(bool enable);
    bool isSecureContext() const { return mSecureContext; }

    // Configure RGBA_8888 (linear or UBWC via privateHandleFlags) -> Venus YUV.
    bool configureRgbaToYuv(uint32_t width, uint32_t height,
                            uint32_t srcStridePixels, int32_t privateHandleFlags,
                            OutputMode preferredOutput, bool fullRange, uint32_t srcRows = 0);

    // Configure Venus linear NV12 -> Venus linear NV12 (for decoder C2D deinterlace).
    bool configureYuvToYuv(uint32_t width, uint32_t height, bool interlaced);

    // Configure Venus NV12_UBWC (progressive or interlaced 2-field) -> Venus linear NV12
    // (for IRIS1 MPEG-2 CPU-readback when firmware requires PRIMARY NV12_UBWC).
    bool configureUbwcNv12ToLinearNv12(uint32_t width, uint32_t height, bool interlaced);

    bool isConfigured() const { return mConfigured; }
    bool isUsingGpuC2d() const { return mUsingGpuC2d; }
    bool isYuvMode() const { return mYuvMode; }
    bool isInterlaced() const { return mInterlaced; }
    uint32_t v4l2OutputPixFmt() const { return mV4l2OutFmt; }
    uint32_t outputBufSize() const { return mOutputBufSize; }
    bool needsReconfig(uint32_t width, uint32_t height,
                       uint32_t srcStridePixels, int32_t privateHandleFlags, uint32_t srcRows = 0) const;
    bool needsYuvReconfig(uint32_t width, uint32_t height, bool interlaced,
                          bool srcUbwc = false) const;

    // Convert RGBA_8888 dmabuf (srcFd, srcSize) into Venus YUV ION buffer (dstFd, dstVaddr, dstSize).
    bool convert(int srcFd, uint32_t srcSize,
                 int dstFd, void* dstVaddr, uint32_t dstSize, uint32_t srcOffset = 0);

    // Optional per-frame diagnostics. Normal conversions never read a clock.
    struct Timings {
        uint64_t mapNs = 0;
        uint64_t finishNs = 0;
        uint64_t unmapNs = 0;
        bool dstCacheHit = false;
    };
    bool convertTimed(int srcFd, uint32_t srcSize, int dstFd, void* dstVaddr,
                      uint32_t dstSize, uint32_t srcOffset, Timings* timings);

    // Convert/deinterlace Venus linear NV12 dmabuf (srcFd, srcSize) into Venus linear NV12
    // dmabuf (dstFd, optional dstVaddr, dstSize).
    bool convertYuv(int srcFd, uint32_t srcSize,
                    int dstFd, void* dstVaddr, uint32_t dstSize);

    // Pure CPU bob-deinterlace fallback for Venus linear NV12 (top-field linear interpolation).
    static bool DeinterlaceVenusNv12Cpu(const uint8_t* src, uint8_t* dst,
                                        uint32_t width, uint32_t height);

    void reset();

private:
    struct CachedGpuMap {
        uint64_t device = 0;
        uint32_t size = 0;
        void* vaddr = nullptr;
        void* gpuAddr = nullptr;
    };

    void clearSurfacesLocked();
    void clearDstGpuMapsLocked();

    mutable std::mutex mLock;
    bool mConfigured = false;
    bool mUsingGpuC2d = false;
    bool mSecureContext = false;
    bool mYuvMode = false;
    bool mSrcYuvUbwc = false;
    bool mInterlaced = false;
    uint32_t mSrcBufSize = 0;
    uint32_t mWidth = 0;
    uint32_t mHeight = 0;
    uint32_t mDstWidth = 0;
    uint32_t mDstHeight = 0;
    uint32_t mSrcStridePixels = 0;
    int32_t mFlags = 0;
    bool mFullRange = false;
#ifndef OPENC2_MAINLINE
    C2D_TARGET_CONFIG mRotation = C2D_TARGET_ROTATE_0;
#else
    uint32_t mRotation = 0;
#endif
    uint32_t mMirror = 0;
    OutputMode mOutputMode = OutputMode::NV12_UBWC;
    uint32_t mV4l2OutFmt = 0;
    uint32_t mOutputBufSize = 0;
    uint32_t mSrcYSize = 0;
    uint32_t mDstYSize = 0;
    uint32_t mDstPlane2Offset = 0;

#ifndef OPENC2_MAINLINE
    // Direct libC2D2 surface state for RGBA-to-YUV conversion and deinterlacing.
    uint32_t mSrcSurface = 0;
    uint32_t mDstSurface = 0;
    C2D_RGB_SURFACE_DEF mSrcRgbDef {};
    C2D_YUV_SURFACE_DEF mSrcYuvDef {};
    C2D_YUV_SURFACE_DEF mDstYuvDef {};
    C2D_OBJECT mBlit {};
    std::unordered_map<uint64_t, CachedGpuMap> mDstGpuMaps;
#endif
};

}  // namespace openc2
