/*
 * Copyright (C) 2026 Aman <duckyduckg65@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND.
 * See LICENSE for the full license text.
 */

// Read the board identity and constrain codec capabilities to firmware limits.

#include "OpenC2Platform.h"

#include <algorithm>
#include <sys/system_properties.h>

#include "OpenC2Caps.h"
#include "OpenC2Debug.h"

namespace openc2::OpenC2Platform {

// The board property is fixed at boot. Unknown boards use the default policy.
const std::string& BoardPlatform() {
    static const std::string board = [] {
        char value[PROP_VALUE_MAX] {};
        __system_property_get("ro.board.platform", value);
        return std::string(value);
    }();
    return board;
}

bool IsMsmnile() {
    const auto& board = BoardPlatform();
    return board == "msmnile" || board == "sm8150";
}

bool IsLegacyVenusLayout() {
    const int ov = LegacyVenusLayoutOverride();
    if (ov >= 0) return ov != 0;
    const auto& board = BoardPlatform();
    return board == "msmnile" || board == "sm8150" ||
           board == "atoll" || board == "sm6250" ||
           board == "sm6150" || board == "sdmsteppe" ||
           board == "trinket" || board == "sm6125" ||
           board == "sdmshrike" || board == "sdmmagpie" ||
           board == "sm7150";
}

// SM8150 Venus limits from SYS_INIT_DONE (VIDEO.IR.1.2-00065-PROD-4).
// Width, height, frame rate and bitrate are independent maxima. A stream
// must also fit the macroblock budget per frame and per second. VIDC,
// secure sessions and the board XML can further restrict these limits.
//
// VIDC counts the base layer. Venus reports up to five Hier-P enhancement
// layers for AVC/HEVC (six total) and three for VP8 (four total). VP8
// Hier-P and LTR depend on the controls advertised by the driver.
// The AVC/HEVC limit of one ordinary B-frame does not imply Hier-B support.
void ApplyPlatformCaps(HardwareCaps& caps, C2Component::kind_t kind, CodecType type) {
    if (IsMsmnile()) {
        LimitMsmnileCaps(caps, kind, type);
        return;
    }
    if (IsLegacyVenusLayout() && kind == C2Component::KIND_ENCODER && type != CodecType::HEIC) {
        // Gen3meta firmware accepts the Hier-B menu item but its short intra-period
        // command fails with HFI_ERR_SESSION_CMDSIZE. Ordinary B frames work.
        caps.maxHierBLayers = 0;
        if (type == CodecType::VP8) {
            caps.maxBFrames = 0;
            return;
        }
        caps.maxBFrames = std::min(caps.maxBFrames, 1u);
        caps.maxLtrCount = std::min(caps.maxLtrCount, 4u);
        caps.maxHierPLayers = std::min(caps.maxHierPLayers, 6u);
        caps.maxSliceMB = std::min(caps.maxSliceMB, 34560u);
        if (caps.maxSliceBytes) {
            caps.minSliceBytes = std::max(caps.minSliceBytes, 512u);
            caps.maxSliceBytes = std::min(caps.maxSliceBytes, 500000u);
        }
    }
}

void LimitMsmnileCaps(HardwareCaps& caps, C2Component::kind_t kind, CodecType type) {
    const bool isDecoder = kind == C2Component::KIND_DECODER;
    const bool isEncoder = kind == C2Component::KIND_ENCODER;
    if (!isDecoder && !isEncoder) return;

    if (isEncoder) {
        if (type == CodecType::AVC) caps.maxQp = std::min(caps.maxQp, 51);
        if (type == CodecType::HEVC || type == CodecType::HEIC) {
            caps.maxQp = std::min(caps.maxQp, 63);
        }
    }
    if (type == CodecType::HEIC) return;
    const bool vp8 = type == CodecType::VP8;
    const bool mpeg2 = type == CodecType::MPEG2;
    const uint32_t dimension = mpeg2 ? 1920 : vp8 ? 4096 : 8192;
    caps.minWidth = std::max(caps.minWidth, 96u);
    caps.minHeight = std::max(caps.minHeight, 96u);
    caps.maxWidth = std::min(caps.maxWidth, dimension);
    caps.maxHeight = std::min(caps.maxHeight, dimension);
    caps.maxFrameRate = mpeg2 ? 30 : vp8 ? 240 : 480;
    const uint32_t bitrate = mpeg2 ? 40000000u :
            vp8 ? (isDecoder ? 100000000u : 40000000u) :
                  (isDecoder ? 220000000u : 160000000u);
    caps.maxBitrate = caps.maxBitrate ? std::min(caps.maxBitrate, bitrate) : bitrate;
    if (!isEncoder) return;

    // Gen3meta accepts the Hier-B menu item but its short intra-period
    // command fails with HFI_ERR_SESSION_CMDSIZE. Ordinary B frames work.
    caps.maxHierBLayers = 0;
    if (vp8) {
        caps.maxBFrames = 0;
        return;
    }
    caps.maxBFrames = std::min(caps.maxBFrames, 1u);
    caps.maxLtrCount = std::min(caps.maxLtrCount, 4u);
    caps.maxHierPLayers = std::min(caps.maxHierPLayers, 6u);
    caps.maxSliceMB = std::min(caps.maxSliceMB, 34560u);
    if (caps.maxSliceBytes) {
        caps.minSliceBytes = std::max(caps.minSliceBytes, 512u);
        caps.maxSliceBytes = std::min(caps.maxSliceBytes, 500000u);
    }
}

}  // namespace openc2::OpenC2Platform
