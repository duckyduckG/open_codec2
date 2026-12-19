/*
 * Copyright (C) 2026 Aman <duckyduckg65@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND.
 * See LICENSE for the full license text.
 */

// Mirror linear video on the CPU while preserving the order of each chroma pair.

#include "OpenC2FastCV.h"

#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif
#include <cstring>

namespace openc2 {

bool OpenC2FastCV::FlipNv12(const uint8_t* srcY, uint32_t srcStride, uint32_t srcScanlines,
                            uint8_t* dstY, uint32_t dstStride, uint32_t dstScanlines,
                            uint32_t width, uint32_t height, FlipDir dir) {
    if (!srcY || !dstY || srcY == dstY || width < 2 || height < 2 ||
        ((width | height) & 1u) || dir > FlipDir::BOTH ||
        srcStride < width || dstStride < width ||
        srcScanlines < height || dstScanlines < height) {
        return false;
    }

    const uint32_t uvHeight = height / 2u;
    const uint32_t uvPairs = width / 2u;
    const uint8_t* srcUv = srcY + static_cast<size_t>(srcStride) * srcScanlines;
    uint8_t* dstUv = dstY + static_cast<size_t>(dstStride) * dstScanlines;

    const bool flipH = (dir == FlipDir::HORIZONTAL || dir == FlipDir::BOTH);
    const bool flipV = (dir == FlipDir::VERTICAL || dir == FlipDir::BOTH);

    // 1. Y plane (8-bit luma, equivalent to fcvFlipu8)
    for (uint32_t y = 0; y < height; ++y) {
        const uint32_t srcRowIdx = flipV ? (height - 1u - y) : y;
        const uint8_t* sRow = srcY + static_cast<size_t>(srcRowIdx) * srcStride;
        uint8_t* dRow = dstY + static_cast<size_t>(y) * dstStride;
        if (!flipH) {
            std::memcpy(dRow, sRow, width);
        } else {
            uint32_t x = 0;
#if defined(__ARM_NEON)
            for (; width - x >= 16; x += 16) {
                const auto v = vrev64q_u8(vld1q_u8(sRow + width - x - 16));
                vst1q_u8(dRow + x, vextq_u8(v, v, 8));
            }
#endif
            for (; x < width; ++x) {
                dRow[x] = sRow[width - 1u - x];
            }
        }
    }

    // 2. UV plane (16-bit interleaved CbCr pairs, equivalent to fcvFlipu16)
    for (uint32_t y = 0; y < uvHeight; ++y) {
        const uint32_t srcRowIdx = flipV ? (uvHeight - 1u - y) : y;
        const uint8_t* sRow = srcUv + static_cast<size_t>(srcRowIdx) * srcStride;
        uint8_t* dRow = dstUv + static_cast<size_t>(y) * dstStride;
        if (!flipH) {
            std::memcpy(dRow, sRow, uvPairs * sizeof(uint16_t));
        } else {
            uint32_t x = 0;
#if defined(__ARM_NEON)
            for (; uvPairs - x >= 8; x += 8) {
                const auto pairs = vld1q_u8(sRow + width - 2 * x - 16);
                const auto v = vreinterpretq_u8_u16(vrev64q_u16(vreinterpretq_u16_u8(pairs)));
                vst1q_u8(dRow + 2 * x, vextq_u8(v, v, 8));
            }
#endif
            for (; x < uvPairs; ++x) {
                const uint32_t srcPair = 2u * (uvPairs - 1u - x);
                dRow[2u * x] = sRow[srcPair];
                dRow[2u * x + 1u] = sRow[srcPair + 1u];
            }
        }
    }

    return true;
}

}  // namespace openc2
