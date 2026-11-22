/*
 * Copyright (C) 2026 Aman <duckyduckg65@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND.
 * See LICENSE for the full license text.
 */

#pragma once

#include <c2d2.h>
#include <cstddef>
#include <cstdint>
#include <mutex>

namespace openc2 {

// C2D GPU color converter calling libC2D2 directly with kernel
// <media/msm_media_info.h> alignment macros.
// Includes a CPU BT.601 fallback for linear RGBA_8888 if GPU C2D is unavailable.
class OpenC2C2d {
public:
    enum class OutputMode {
        NV12_UBWC,   // V4L2_PIX_FMT_NV12_UBWC (default video encoder target)
        NV12_128M,   // V4L2_PIX_FMT_NV12 (linear Venus 128x32 aligned)
        NV12_512,    // V4L2_PIX_FMT_NV12_512 (HEIC grid target)
    };

    OpenC2C2d() = default;
    ~OpenC2C2d();

    OpenC2C2d(const OpenC2C2d&) = delete;
    OpenC2C2d& operator=(const OpenC2C2d&) = delete;

    // Optional rotation in clockwise degrees (0, 90, 180, 270); applied when configured.
    void setRotation(int32_t rotationDegrees);

    // Enable/disable secure (protected) C2D context (no CPU mmap; uses C2D protected surface flags).
    void enableSecureContext(bool enable);
    bool isSecureContext() const { return mSecureContext; }

    // Configure RGBA_8888 (linear or UBWC via privateHandleFlags) -> Venus YUV.
    bool configureRgbaToYuv(uint32_t width, uint32_t height,
                            uint32_t srcStridePixels, int32_t privateHandleFlags,
                            OutputMode preferredOutput, bool fullRange);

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
                       uint32_t srcStridePixels, int32_t privateHandleFlags) const;
    bool needsYuvReconfig(uint32_t width, uint32_t height, bool interlaced,
                          bool srcUbwc = false) const;

    // Convert RGBA_8888 dmabuf (srcFd, srcSize) into Venus YUV ION buffer (dstFd, dstVaddr, dstSize).
    bool convert(int srcFd, uint32_t srcSize,
                 int dstFd, void* dstVaddr, uint32_t dstSize);

    // Convert/deinterlace Venus linear NV12 dmabuf (srcFd, srcSize) into Venus linear NV12
    // dmabuf (dstFd, optional dstVaddr, dstSize).
    bool convertYuv(int srcFd, uint32_t srcSize,
                    int dstFd, void* dstVaddr, uint32_t dstSize);

    // Pure CPU bob-deinterlace fallback for Venus linear NV12 (top-field linear interpolation).
    static bool DeinterlaceVenusNv12Cpu(const uint8_t* src, uint8_t* dst,
                                        uint32_t width, uint32_t height);

    void reset();

private:
    void clearSurfacesLocked();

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
    C2D_TARGET_CONFIG mRotation = C2D_TARGET_ROTATE_0;
    OutputMode mOutputMode = OutputMode::NV12_UBWC;
    uint32_t mV4l2OutFmt = 0;
    uint32_t mOutputBufSize = 0;
    uint32_t mSrcYSize = 0;
    uint32_t mDstYSize = 0;

    // Direct libC2D2 surface state for RGBA-to-YUV conversion and deinterlacing.
    uint32_t mSrcSurface = 0;
    uint32_t mDstSurface = 0;
    C2D_RGB_SURFACE_DEF mSrcRgbDef {};
    C2D_YUV_SURFACE_DEF mSrcYuvDef {};
    C2D_YUV_SURFACE_DEF mDstYuvDef {};
    C2D_OBJECT mBlit {};
};

}  // namespace openc2
