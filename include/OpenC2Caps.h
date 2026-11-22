/*
 * Copyright (C) 2026 Aman <duckyduckg65@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND.
 * See LICENSE for the full license text.
 */

#pragma once

#include <cstdint>
#include <vector>

#include "OpenC2Registry.h"

namespace openc2 {

// Hardware capabilities dynamically probed from /dev/video32 & /dev/video33
// via VIDIOC_QUERYCAP, VIDIOC_ENUM_FMT, VIDIOC_ENUM_FRAMESIZES,
// VIDIOC_QUERYCTRL, and VIDIOC_QUERYMENU.
struct HardwareCaps {
    bool probed = false;
    uint32_t minWidth = 0;
    uint32_t maxWidth = 0;
    uint32_t stepWidth = 0;
    uint32_t minHeight = 0;
    uint32_t maxHeight = 0;
    uint32_t stepHeight = 0;
    uint32_t minBitrate = 0;
    uint32_t maxBitrate = 0;
    int32_t minQp = 0;
    int32_t maxQp = 0;
    uint32_t maxLtrCount = 0;
    uint32_t maxHierPLayers = 0;
    uint32_t maxBFrames = 0;

    // Driver-probed optional feature/control support (keeps HAL common across
    // legacy and newer msm_vidc kernels without target-specific hardcodes).
    bool hasBitrateSavings = false;
    bool hasOperatingRate = false;
    bool hasLowLatencyHint = false;
    bool hasBufferSizeLimit = false;
    bool hasVpeCscCustomMatrix = false;

    std::vector<uint32_t> supportedProfiles;
    std::vector<uint32_t> supportedLevels;
};

// Probes and caches V4L2 capabilities per (isDecoder, CodecType, isSecure).
HardwareCaps ProbeHardwareCaps(bool isDecoder, CodecType type, bool isSecure = false);

// Pure conversion/sizing helpers (also unit-tested on host):
std::vector<uint32_t> V4l2ProfileMaskToC2(CodecType type, uint32_t mask, bool disableHdr = false);
std::vector<uint32_t> V4l2LevelRangeToC2(CodecType type, int32_t maxLvl, bool hevcHighTier = false);

// Computes the maximum input bitstream buffer size for the given codec and dimensions.
uint32_t ComputeMaxInputBufferSize(CodecType type,
                                   uint32_t width, uint32_t height,
                                   uint32_t maxWidth, uint32_t maxHeight,
                                   bool isSecure, bool disableHdr = false);

}  // namespace openc2
