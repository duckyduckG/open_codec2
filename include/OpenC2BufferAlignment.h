/*
 * Copyright (C) 2026 Aman <duckyduckg65@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND.
 * See LICENSE for the full license text.
 */

#pragma once

// Compute graphic dimensions, byte strides, plane offsets and allocation sizes.

#include <cstdint>

#include "OpenC2PixelFormat.h"

namespace openc2 {

// Graphic dimensions are pixels/rows. C2D strides, offsets and sizes are bytes.
enum class Packing {
    Venus,
    Ubwc,
    Tp10Ubwc,
    P010,
    P010Ubwc
};

struct YuvLayout {
    uint32_t stride;
    uint32_t yRows;
    uint32_t uvRows;
    uint32_t uvOffset;
    uint32_t bytes;
};

// HAL pixel formats and negotiated driver packing are separate namespaces.
// A camera FLEX handle describes a frame geometry but may store a whole batch.
uint32_t alignedWidth(uint32_t pixels, uint32_t halFormat);
uint32_t alignedHeight(uint32_t rows, uint32_t halFormat);

struct C2dLayout {
    uint32_t stride;
    uint32_t ySize;
    uint32_t bytes;
};

C2dLayout c2dLayout(uint32_t width, uint32_t height, uint32_t halFormat,
                    uint32_t grallocPixels = 0, uint32_t grallocRows = 0);

uint32_t alignedWidth(uint32_t pixels, Packing packing);
uint32_t alignedHeight(uint32_t rows, Packing packing);
uint32_t calcStride(uint32_t pixels, Packing packing);
uint32_t calcYSize(uint32_t width, uint32_t height, Packing packing);
uint32_t calcSize(uint32_t width, uint32_t height, Packing packing);
uint32_t rgbaStride(uint32_t width, uint32_t grallocPixels, bool ubwc);
uint32_t rgbaSize(uint32_t width, uint32_t height, uint32_t grallocPixels, bool ubwc);
// Linear encoder ports can explicitly negotiate camera FLEX or HEIF storage.
YuvLayout nv12PortLayout(uint32_t width, uint32_t height, uint32_t halFormat);
YuvLayout yuvLayout(uint32_t width, uint32_t height, Packing packing);
YuvLayout ubwcReadbackLayout(uint32_t width, uint32_t height, bool interlaced);

}  // namespace openc2
