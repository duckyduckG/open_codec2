/*
 * Copyright (C) 2026 Aman <duckyduckg65@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND.
 * See LICENSE for the full license text.
 */

#pragma once

#include <cstddef>
#include <cstdint>

namespace openc2 {

// CPU fallback helpers for horizontal and vertical linear NV12/NV21 plane flipping.
class OpenC2FastCV {
public:
    enum class FlipDir : uint32_t {
        NONE       = 0,
        HORIZONTAL = 1,
        VERTICAL   = 2,
        BOTH       = 3,
    };

    // Flip a linear NV12/NV21 frame from src to dst.
    // srcY/dstY: start of Y plane (stride bytes per row, scanlines rows before UV plane).
    // width/height: active frame dimensions (even).
    // Returns false on invalid arguments or insufficient buffer size.
    static bool FlipNv12(const uint8_t* srcY, uint32_t srcStride, uint32_t srcScanlines,
                         uint8_t* dstY, uint32_t dstStride, uint32_t dstScanlines,
                         uint32_t width, uint32_t height, FlipDir dir);
};

}  // namespace openc2
