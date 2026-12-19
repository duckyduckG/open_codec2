/*
 * Copyright (C) 2026 Aman <duckyduckg65@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND.
 * See LICENSE for the full license text.
 */

#pragma once

// Name Android and Qualcomm pixel formats used in allocation and conversion.

#include <cstdint>
#include <QtiGrallocDefs.h>
#include <system/graphics-base-v1.0.h>

namespace openc2 {

namespace PixFmt {
static constexpr uint32_t HAL_RGBA_8888       = HAL_PIXEL_FORMAT_RGBA_8888;
static constexpr uint32_t HAL_RGBX_8888       = HAL_PIXEL_FORMAT_RGBX_8888;
static constexpr uint32_t HAL_YV12            = HAL_PIXEL_FORMAT_YV12;
static constexpr uint32_t HAL_YCBCR_420_SP    = HAL_PIXEL_FORMAT_YCbCr_420_SP;
static constexpr uint32_t HAL_UYVY            = HAL_PIXEL_FORMAT_CbYCrY_422_I;
static constexpr uint32_t VENUS_NV21          = HAL_PIXEL_FORMAT_YCrCb_420_SP_VENUS;
static constexpr uint32_t NV12_LINEAR_FLEX    = HAL_PIXEL_FORMAT_NV12_LINEAR_FLEX;
static constexpr uint32_t NV12_UBWC_FLEX      = HAL_PIXEL_FORMAT_NV12_UBWC_FLEX;
static constexpr uint32_t NV12_UBWC_FLEX_2    = HAL_PIXEL_FORMAT_NV12_UBWC_FLEX_2_BATCH;
static constexpr uint32_t NV12_UBWC_FLEX_4    = HAL_PIXEL_FORMAT_NV12_UBWC_FLEX_4_BATCH;
static constexpr uint32_t NV12_UBWC_FLEX_8    = HAL_PIXEL_FORMAT_NV12_UBWC_FLEX_8_BATCH;
// Internal C2D identifier. Gralloc supplies RGBA plus the UBWC private flag.
static constexpr uint32_t RGBA_UBWC           = 0xc2000000u;
static constexpr uint32_t HAL_YCRCB_420_SP    = HAL_PIXEL_FORMAT_YCRCB_420_SP;             /* 0x11 */
static constexpr uint32_t HAL_IMPL_DEFINED    = HAL_PIXEL_FORMAT_IMPLEMENTATION_DEFINED;    /* 0x22 */
static constexpr uint32_t HAL_YCBCR_420_888   = HAL_PIXEL_FORMAT_YCBCR_420_888;             /* 0x23 */
static constexpr uint32_t HAL_NV12_ENCODEABLE = HAL_PIXEL_FORMAT_NV12_ENCODEABLE;           /* 0x102 */
static constexpr uint32_t HAL_NV12_HEIF       = HAL_PIXEL_FORMAT_NV12_HEIF;                 /* 0x116 */
static constexpr uint32_t VENUS_NV12          = HAL_PIXEL_FORMAT_YCbCr_420_SP_VENUS;        /* 0x7FA30C04 */
static constexpr uint32_t VENUS_NV12_UBWC     = HAL_PIXEL_FORMAT_YCbCr_420_SP_VENUS_UBWC;   /* 0x7FA30C06 */
static constexpr uint32_t VENUS_TP10_UBWC     = HAL_PIXEL_FORMAT_YCbCr_420_TP10_UBWC;       /* 0x7FA30C09 */
static constexpr uint32_t VENUS_P010          = HAL_PIXEL_FORMAT_YCbCr_420_P010_VENUS;      /* 0x7FA30C0A */
static constexpr uint32_t VENUS_NV12_HEIF     = 0x7FA30C0Bu;                                /* QCOM legacy NV12 HEIF */
}  // namespace PixFmt

}  // namespace openc2
