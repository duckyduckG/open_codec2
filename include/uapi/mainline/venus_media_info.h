/*
 * Copyright (C) 2026 Aman <duckyduckg65@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND.
 * See LICENSE for the full license text.
 */

#pragma once

// Mainline Linux qcom-venus plane alignment definitions
// (drivers/media/platform/qcom/venus/helpers.c: 128-byte stride, 32-line slice,
// 4096-byte buffer alignment for linear NV12/P010 and RGBA8888).

#include <cstdint>

#ifndef MSM_MEDIA_ALIGN
#define MSM_MEDIA_ALIGN(__sz, __align) (((__sz) + ((__align) - 1u)) & ~((__align) - 1u))
#endif

enum {
    COLOR_FMT_NV12_128 = 0,
    COLOR_FMT_NV12_512 = 1,
    COLOR_FMT_NV12_UBWC = 2,
    COLOR_FMT_NV12_BPP10_UBWC = 3,
    COLOR_FMT_P010 = 4,
    COLOR_FMT_P010_UBWC = 5,
    COLOR_FMT_RGBA8888 = 6,
    COLOR_FMT_RGBA8888_UBWC = 7,
};

static inline uint32_t VENUS_Y_STRIDE(uint32_t fmt, uint32_t width) {
    if (width == 0) return 0;
    if (fmt == COLOR_FMT_P010 || fmt == COLOR_FMT_P010_UBWC) {
        return MSM_MEDIA_ALIGN(width * 2u, 128u);
    }
    return MSM_MEDIA_ALIGN(width, 128u);
}

static inline uint32_t VENUS_Y_SCANLINES(uint32_t /*fmt*/, uint32_t height) {
    return height ? MSM_MEDIA_ALIGN(height, 32u) : 0;
}

static inline uint32_t VENUS_UV_SCANLINES(uint32_t /*fmt*/, uint32_t height) {
    return height ? MSM_MEDIA_ALIGN((height + 1u) / 2u, 16u) : 0;
}

static inline uint32_t VENUS_RGB_STRIDE(uint32_t /*fmt*/, uint32_t width) {
    return width ? MSM_MEDIA_ALIGN(width * 4u, 128u) : 0;
}

static inline uint32_t VENUS_Y_META_STRIDE(uint32_t /*fmt*/, uint32_t /*width*/) {
    return 0;
}

static inline uint32_t VENUS_Y_META_SCANLINES(uint32_t /*fmt*/, uint32_t /*height*/) {
    return 0;
}

static inline uint32_t VENUS_BUFFER_SIZE(uint32_t fmt, uint32_t width, uint32_t height) {
    if (width == 0 || height == 0) return 0;
    if (fmt == COLOR_FMT_RGBA8888 || fmt == COLOR_FMT_RGBA8888_UBWC) {
        return MSM_MEDIA_ALIGN(VENUS_RGB_STRIDE(fmt, width) * height, 4096u);
    }
    const uint32_t stride = VENUS_Y_STRIDE(fmt, width);
    const uint32_t rows = VENUS_Y_SCANLINES(fmt, height) + VENUS_UV_SCANLINES(fmt, height);
    // Mainline drivers/media/platform/qcom/venus/helpers.c adds SZ_4K tail padding
    // to the UV plane (uv_plane = uv_stride * uv_sclines + SZ_4K) and enforces
    // vb2_plane_size >= sizeimage in venus_helper_vb2_buf_prepare().
    return MSM_MEDIA_ALIGN(stride * rows + 4096u, 4096u);
}

static inline uint32_t VENUS_BUFFER_SIZE_USED(uint32_t fmt, uint32_t width, uint32_t height,
                                              uint32_t interlaced) {
    const uint32_t base = VENUS_BUFFER_SIZE(fmt, width, height);
    return interlaced ? base * 2u : base;
}
