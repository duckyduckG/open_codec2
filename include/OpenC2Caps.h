/*
 * Copyright (C) 2026 Aman <duckyduckg65@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND.
 * See LICENSE for the full license text.
 */

#pragma once

// Probe V4L2 formats and control ranges to determine codec capabilities.

#include <C2Config.h>
#include <cstdint>
#include <vector>

#include "OpenC2Registry.h"

namespace openc2 {

// Vendor Codec2 ABI. VP8 profiles and versions use the same numeric
// base in separate fields. HEVC High below 4 has no public C2 enum.
namespace VendorProfileLevel {
inline constexpr uint32_t kHevcHigh1 = 0x70000100u;
inline constexpr uint32_t kVp8Profile0 = 0x70000200u;
inline constexpr uint32_t kVp8Version0 = 0x70000200u;
}  // namespace VendorProfileLevel

namespace InputBufferLimits {
inline constexpr uint32_t kMacroblockSide = 16;
inline constexpr uint32_t kPixelsPerBlock = kMacroblockSide * kMacroblockSide;
inline constexpr uint32_t kYuv420BytesPerBlock = kPixelsPerBlock * 3 / 2;
inline constexpr uint32_t kFullHdBlocks = 1920 * 1088 / kPixelsPerBlock;
inline constexpr uint32_t k4kBlocks = 4096 * 2304 / kPixelsPerBlock;
inline constexpr uint32_t kAlignmentBytes = 4u * 1024u;
}  // namespace InputBufferLimits

// Hardware capabilities dynamically probed from /dev/video32 & /dev/video33
// via VIDIOC_QUERYCAP, VIDIOC_ENUM_FMT, VIDIOC_ENUM_FRAMESIZES,
// VIDIOC_QUERYCTRL, and VIDIOC_QUERYMENU.
struct HardwareCaps {
    static constexpr uint32_t kFallbackMinDimension = 96;
    static constexpr uint32_t kFallbackMaxDimension = 4096;
    static constexpr uint32_t kFallbackDimensionStep = 2;
    static constexpr uint32_t kFallbackMaxBitrate = 220'000'000;
    static constexpr int32_t kFallbackMaxQp = 51;
    static constexpr int32_t kPackedQpMax = 0x7f7f7f;
    static constexpr int32_t kVp8MaxHierPLayers = 4;
    static constexpr int32_t kVp8MaxLtrCount = 2;

    bool probed = false;
    bool isMainlineVenus = false;
    uint32_t minWidth = 0;
    uint32_t maxWidth = 0;
    uint32_t stepWidth = 0;
    uint32_t minHeight = 0;
    uint32_t maxHeight = 0;
    uint32_t stepHeight = 0;
    uint32_t minBitrate = 0;
    uint32_t maxBitrate = 0;
    uint32_t maxSliceMB = 0;
    uint32_t minSliceBytes = 0;
    uint32_t maxSliceBytes = 0;
    int32_t minQp = 0;
    int32_t maxQp = 0;
    uint32_t maxLtrCount = 0;
    uint32_t maxHierPLayers = 0;
    uint32_t maxHierBLayers = 0;
    uint32_t maxFrameRate = 0;
    uint32_t maxBFrames = 0;

    // Driver-probed optional feature/control support (keeps HAL common across
    // legacy and newer msm_vidc kernels without target-specific hardcodes).
    bool hasBitrateSavings = false;
    bool hasOperatingRate = false;
    bool hasLowLatencyHint = false;
    bool hasBufferSizeLimit = false;
    bool hasVpeCscCustomMatrix = false;

    uint32_t defaultProfile = C2Config::PROFILE_UNUSED;
    std::vector<uint32_t> supportedProfiles;
    std::vector<uint32_t> supportedLevels;
    bool hasHevcTier = false;
};

// Probes and caches V4L2 capabilities per (kind, CodecType, isSecure).
HardwareCaps ProbeHardwareCaps(C2Component::kind_t kind, CodecType type, bool isSecure = false);
void ClearHardwareCapsCacheForTesting();

// Missing VP8 controls use -1. Validate each tool independently.
void ApplyVp8ControlRanges(HardwareCaps& caps, int32_t maxLayers, int32_t layers,
                           int32_t count, int32_t mark, int32_t mask);

// Pure conversion/sizing helpers (also unit-tested on host):
std::vector<uint32_t> V4l2ProfileMaskToC2(CodecType type, uint32_t mask, bool disableHdr = false);
std::vector<uint32_t> V4l2LevelRangeToC2(CodecType type, int32_t maxLvl, bool hevcHighTier = false);

// Computes the maximum input bitstream buffer size for the given codec and dimensions.
uint32_t ComputeMaxInputBufferSize(CodecType type,
                                   uint32_t width, uint32_t height,
                                   uint32_t maxWidth, uint32_t maxHeight,
                                   bool isSecure, bool disableHdr = false);

}  // namespace openc2
