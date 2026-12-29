/*
 * Copyright (C) 2026 Aman <duckyduckg65@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND.
 * See LICENSE for the full license text.
 */

// Probe each codec on the driver and cache the limits used by Codec2.

#define LOG_TAG "OpenC2Caps"

#include "OpenC2Caps.h"

#include <cerrno>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <algorithm>
#include <cstring>
#include <map>
#include <mutex>
#include <tuple>
#include <utility>
#include <vector>

#include "OpenC2Debug.h"
#include "OpenC2Menu.h"
#include "OpenC2Platform.h"
#include "OpenC2VendorXML.h"
#include "OpenC2V4l2.h"

namespace openc2 {

namespace {

static bool IsHdrProfile(uint32_t c2Prof) {
    return c2Prof == C2Config::PROFILE_HEVC_MAIN_10 ||
           c2Prof == C2Config::PROFILE_VP9_2 ||
           c2Prof == C2Config::PROFILE_VP9_3;
}

static bool TranslateV4l2ProfileToC2(CodecType type, int32_t v4l2Prof, uint32_t* outC2) {
    switch (type) {
        case CodecType::AVC:
            switch (v4l2Prof) {
                case V4L2_MPEG_VIDEO_H264_PROFILE_BASELINE:
                    *outC2 = C2Config::PROFILE_AVC_BASELINE; return true;
                case V4L2_MPEG_VIDEO_H264_PROFILE_CONSTRAINED_BASELINE:
                    *outC2 = C2Config::PROFILE_AVC_CONSTRAINED_BASELINE; return true;
                case V4L2_MPEG_VIDEO_H264_PROFILE_MAIN:
                    *outC2 = C2Config::PROFILE_AVC_MAIN; return true;
                case V4L2_MPEG_VIDEO_H264_PROFILE_HIGH:
                    *outC2 = C2Config::PROFILE_AVC_HIGH; return true;
                case V4L2_MPEG_VIDEO_H264_PROFILE_CONSTRAINED_HIGH:
                    *outC2 = C2Config::PROFILE_AVC_CONSTRAINED_HIGH; return true;
                default:
                    return false;
            }
        case CodecType::HEVC:
        case CodecType::HEIC:
            switch (v4l2Prof) {
                case V4L2_MPEG_VIDEO_HEVC_PROFILE_MAIN:
                    *outC2 = C2Config::PROFILE_HEVC_MAIN; return true;
                case V4L2_MPEG_VIDEO_HEVC_PROFILE_MAIN_10:
                    *outC2 = C2Config::PROFILE_HEVC_MAIN_10; return true;
                case V4L2_MPEG_VIDEO_HEVC_PROFILE_MAIN_STILL_PICTURE:
                    *outC2 = C2Config::PROFILE_HEVC_MAIN_STILL; return true;
                default:
                    return false;
            }
        case CodecType::VP9:
            switch (v4l2Prof) {
                case V4L2_MPEG_VIDEO_VP9_PROFILE_0:
                    *outC2 = C2Config::PROFILE_VP9_0; return true;
                case V4L2_MPEG_VIDEO_VP9_PROFILE_1:
                    *outC2 = C2Config::PROFILE_VP9_1; return true;
                case V4L2_MPEG_VIDEO_VP9_PROFILE_2:
                    *outC2 = C2Config::PROFILE_VP9_2; return true;
                case V4L2_MPEG_VIDEO_VP9_PROFILE_3:
                    *outC2 = C2Config::PROFILE_VP9_3; return true;
                default:
                    return false;
            }
        case CodecType::MPEG2:
#ifdef OPENC2_MAINLINE
            switch (v4l2Prof) {
                case V4L2_MPEG_VIDEO_MPEG2_PROFILE_SIMPLE:
                    *outC2 = C2Config::PROFILE_MP2V_SIMPLE; return true;
                case V4L2_MPEG_VIDEO_MPEG2_PROFILE_MAIN:
                    *outC2 = C2Config::PROFILE_MP2V_MAIN; return true;
                case V4L2_MPEG_VIDEO_MPEG2_PROFILE_HIGH:
                    *outC2 = C2Config::PROFILE_MP2V_HIGH; return true;
                default:
                    return false;
            }
#else
            switch (v4l2Prof) {
                case V4L2_MPEG_VIDC_VIDEO_MPEG2_PROFILE_SIMPLE:
                    *outC2 = C2Config::PROFILE_MP2V_SIMPLE; return true;
                case V4L2_MPEG_VIDC_VIDEO_MPEG2_PROFILE_MAIN:
                    *outC2 = C2Config::PROFILE_MP2V_MAIN; return true;
                case V4L2_MPEG_VIDC_VIDEO_MPEG2_PROFILE_HIGH:
                    *outC2 = C2Config::PROFILE_MP2V_HIGH; return true;
                default:
                    return false;
            }
#endif
        case CodecType::VP8:
            if (v4l2Prof < V4L2_MPEG_VIDEO_VP8_PROFILE_0 ||
                v4l2Prof > V4L2_MPEG_VIDEO_VP8_PROFILE_3) return false;
            *outC2 = VendorProfileLevel::kVp8Profile0 + (v4l2Prof - V4L2_MPEG_VIDEO_VP8_PROFILE_0);
            return true;
    }
    return false;
}

static bool TranslateV4l2LevelToC2(CodecType type, int32_t v4l2Lvl, bool highTier, uint32_t* outC2) {
    switch (type) {
        case CodecType::AVC:
            switch (v4l2Lvl) {
                case V4L2_MPEG_VIDEO_H264_LEVEL_1_0:
                    *outC2 = C2Config::LEVEL_AVC_1;
                    return true;
                case V4L2_MPEG_VIDEO_H264_LEVEL_1B:
                    *outC2 = C2Config::LEVEL_AVC_1B;
                    return true;
                case V4L2_MPEG_VIDEO_H264_LEVEL_1_1:
                    *outC2 = C2Config::LEVEL_AVC_1_1;
                    return true;
                case V4L2_MPEG_VIDEO_H264_LEVEL_1_2:
                    *outC2 = C2Config::LEVEL_AVC_1_2;
                    return true;
                case V4L2_MPEG_VIDEO_H264_LEVEL_1_3:
                    *outC2 = C2Config::LEVEL_AVC_1_3;
                    return true;
                case V4L2_MPEG_VIDEO_H264_LEVEL_2_0:
                    *outC2 = C2Config::LEVEL_AVC_2;
                    return true;
                case V4L2_MPEG_VIDEO_H264_LEVEL_2_1:
                    *outC2 = C2Config::LEVEL_AVC_2_1;
                    return true;
                case V4L2_MPEG_VIDEO_H264_LEVEL_2_2:
                    *outC2 = C2Config::LEVEL_AVC_2_2;
                    return true;
                case V4L2_MPEG_VIDEO_H264_LEVEL_3_0:
                    *outC2 = C2Config::LEVEL_AVC_3;
                    return true;
                case V4L2_MPEG_VIDEO_H264_LEVEL_3_1:
                    *outC2 = C2Config::LEVEL_AVC_3_1;
                    return true;
                case V4L2_MPEG_VIDEO_H264_LEVEL_3_2:
                    *outC2 = C2Config::LEVEL_AVC_3_2;
                    return true;
                case V4L2_MPEG_VIDEO_H264_LEVEL_4_0:
                    *outC2 = C2Config::LEVEL_AVC_4;
                    return true;
                case V4L2_MPEG_VIDEO_H264_LEVEL_4_1:
                    *outC2 = C2Config::LEVEL_AVC_4_1;
                    return true;
                case V4L2_MPEG_VIDEO_H264_LEVEL_4_2:
                    *outC2 = C2Config::LEVEL_AVC_4_2;
                    return true;
                case V4L2_MPEG_VIDEO_H264_LEVEL_5_0:
                    *outC2 = C2Config::LEVEL_AVC_5;
                    return true;
                case V4L2_MPEG_VIDEO_H264_LEVEL_5_1:
                    *outC2 = C2Config::LEVEL_AVC_5_1;
                    return true;
                case V4L2_MPEG_VIDEO_H264_LEVEL_5_2:
                    *outC2 = C2Config::LEVEL_AVC_5_2;
                    return true;
                case V4L2_MPEG_VIDEO_H264_LEVEL_6_0:
                    *outC2 = C2Config::LEVEL_AVC_6;
                    return true;
                case V4L2_MPEG_VIDEO_H264_LEVEL_6_1:
                    *outC2 = C2Config::LEVEL_AVC_6_1;
                    return true;
                case V4L2_MPEG_VIDEO_H264_LEVEL_6_2:
                    *outC2 = C2Config::LEVEL_AVC_6_2;
                    return true;
                default:
                    return false;
            }
        case CodecType::HEVC:
        case CodecType::HEIC:
            if (!highTier) {
                switch (v4l2Lvl) {
                    case V4L2_MPEG_VIDEO_HEVC_LEVEL_1:
                        *outC2 = C2Config::LEVEL_HEVC_MAIN_1;
                        return true;
                    case V4L2_MPEG_VIDEO_HEVC_LEVEL_2:
                        *outC2 = C2Config::LEVEL_HEVC_MAIN_2;
                        return true;
                    case V4L2_MPEG_VIDEO_HEVC_LEVEL_2_1:
                        *outC2 = C2Config::LEVEL_HEVC_MAIN_2_1;
                        return true;
                    case V4L2_MPEG_VIDEO_HEVC_LEVEL_3:
                        *outC2 = C2Config::LEVEL_HEVC_MAIN_3;
                        return true;
                    case V4L2_MPEG_VIDEO_HEVC_LEVEL_3_1:
                        *outC2 = C2Config::LEVEL_HEVC_MAIN_3_1;
                        return true;
                    case V4L2_MPEG_VIDEO_HEVC_LEVEL_4:
                        *outC2 = C2Config::LEVEL_HEVC_MAIN_4;
                        return true;
                    case V4L2_MPEG_VIDEO_HEVC_LEVEL_4_1:
                        *outC2 = C2Config::LEVEL_HEVC_MAIN_4_1;
                        return true;
                    case V4L2_MPEG_VIDEO_HEVC_LEVEL_5:
                        *outC2 = C2Config::LEVEL_HEVC_MAIN_5;
                        return true;
                    case V4L2_MPEG_VIDEO_HEVC_LEVEL_5_1:
                        *outC2 = C2Config::LEVEL_HEVC_MAIN_5_1;
                        return true;
                    case V4L2_MPEG_VIDEO_HEVC_LEVEL_5_2:
                        *outC2 = C2Config::LEVEL_HEVC_MAIN_5_2;
                        return true;
                    case V4L2_MPEG_VIDEO_HEVC_LEVEL_6:
                        *outC2 = C2Config::LEVEL_HEVC_MAIN_6;
                        return true;
                    case V4L2_MPEG_VIDEO_HEVC_LEVEL_6_1:
                        *outC2 = C2Config::LEVEL_HEVC_MAIN_6_1;
                        return true;
                    case V4L2_MPEG_VIDEO_HEVC_LEVEL_6_2:
                        *outC2 = C2Config::LEVEL_HEVC_MAIN_6_2;
                        return true;
                    default:
                        return false;
                }
            } else {
                if (v4l2Lvl >= V4L2_MPEG_VIDEO_HEVC_LEVEL_1 &&
                    v4l2Lvl <= V4L2_MPEG_VIDEO_HEVC_LEVEL_3_1) {
                    *outC2 = VendorProfileLevel::kHevcHigh1 + (v4l2Lvl - V4L2_MPEG_VIDEO_HEVC_LEVEL_1);
                    return true;
                }
                switch (v4l2Lvl) {
                    case V4L2_MPEG_VIDEO_HEVC_LEVEL_4:
                        *outC2 = C2Config::LEVEL_HEVC_HIGH_4;
                        return true;
                    case V4L2_MPEG_VIDEO_HEVC_LEVEL_4_1:
                        *outC2 = C2Config::LEVEL_HEVC_HIGH_4_1;
                        return true;
                    case V4L2_MPEG_VIDEO_HEVC_LEVEL_5:
                        *outC2 = C2Config::LEVEL_HEVC_HIGH_5;
                        return true;
                    case V4L2_MPEG_VIDEO_HEVC_LEVEL_5_1:
                        *outC2 = C2Config::LEVEL_HEVC_HIGH_5_1;
                        return true;
                    case V4L2_MPEG_VIDEO_HEVC_LEVEL_5_2:
                        *outC2 = C2Config::LEVEL_HEVC_HIGH_5_2;
                        return true;
                    case V4L2_MPEG_VIDEO_HEVC_LEVEL_6:
                        *outC2 = C2Config::LEVEL_HEVC_HIGH_6;
                        return true;
                    case V4L2_MPEG_VIDEO_HEVC_LEVEL_6_1:
                        *outC2 = C2Config::LEVEL_HEVC_HIGH_6_1;
                        return true;
                    case V4L2_MPEG_VIDEO_HEVC_LEVEL_6_2:
                        *outC2 = C2Config::LEVEL_HEVC_HIGH_6_2;
                        return true;
                    default:
                        return false;
                }
            }
        case CodecType::VP9:
#ifdef OPENC2_MAINLINE
            switch (v4l2Lvl) {
                case V4L2_MPEG_VIDEO_VP9_LEVEL_1_0: *outC2 = C2Config::LEVEL_VP9_1; return true;
                case V4L2_MPEG_VIDEO_VP9_LEVEL_1_1: *outC2 = C2Config::LEVEL_VP9_1_1; return true;
                case V4L2_MPEG_VIDEO_VP9_LEVEL_2_0: *outC2 = C2Config::LEVEL_VP9_2; return true;
                case V4L2_MPEG_VIDEO_VP9_LEVEL_2_1: *outC2 = C2Config::LEVEL_VP9_2_1; return true;
                case V4L2_MPEG_VIDEO_VP9_LEVEL_3_0: *outC2 = C2Config::LEVEL_VP9_3; return true;
                case V4L2_MPEG_VIDEO_VP9_LEVEL_3_1: *outC2 = C2Config::LEVEL_VP9_3_1; return true;
                case V4L2_MPEG_VIDEO_VP9_LEVEL_4_0: *outC2 = C2Config::LEVEL_VP9_4; return true;
                case V4L2_MPEG_VIDEO_VP9_LEVEL_4_1: *outC2 = C2Config::LEVEL_VP9_4_1; return true;
                case V4L2_MPEG_VIDEO_VP9_LEVEL_5_0: *outC2 = C2Config::LEVEL_VP9_5; return true;
                case V4L2_MPEG_VIDEO_VP9_LEVEL_5_1: *outC2 = C2Config::LEVEL_VP9_5_1; return true;
                case V4L2_MPEG_VIDEO_VP9_LEVEL_5_2: *outC2 = C2Config::LEVEL_VP9_5_2; return true;
                case V4L2_MPEG_VIDEO_VP9_LEVEL_6_0: *outC2 = C2Config::LEVEL_VP9_6; return true;
                case V4L2_MPEG_VIDEO_VP9_LEVEL_6_1: *outC2 = C2Config::LEVEL_VP9_6_1; return true;
                case V4L2_MPEG_VIDEO_VP9_LEVEL_6_2: *outC2 = C2Config::LEVEL_VP9_6_2; return true;
                default: return false;
            }
#else
            switch (v4l2Lvl) {
                case V4L2_MPEG_VIDC_VIDEO_VP9_LEVEL_1:
                    *outC2 = C2Config::LEVEL_VP9_1;
                    return true;
                case V4L2_MPEG_VIDC_VIDEO_VP9_LEVEL_11:
                    *outC2 = C2Config::LEVEL_VP9_1_1;
                    return true;
                case V4L2_MPEG_VIDC_VIDEO_VP9_LEVEL_2:
                    *outC2 = C2Config::LEVEL_VP9_2;
                    return true;
                case V4L2_MPEG_VIDC_VIDEO_VP9_LEVEL_21:
                    *outC2 = C2Config::LEVEL_VP9_2_1;
                    return true;
                case V4L2_MPEG_VIDC_VIDEO_VP9_LEVEL_3:
                    *outC2 = C2Config::LEVEL_VP9_3;
                    return true;
                case V4L2_MPEG_VIDC_VIDEO_VP9_LEVEL_31:
                    *outC2 = C2Config::LEVEL_VP9_3_1;
                    return true;
                case V4L2_MPEG_VIDC_VIDEO_VP9_LEVEL_4:
                    *outC2 = C2Config::LEVEL_VP9_4;
                    return true;
                case V4L2_MPEG_VIDC_VIDEO_VP9_LEVEL_41:
                    *outC2 = C2Config::LEVEL_VP9_4_1;
                    return true;
                case V4L2_MPEG_VIDC_VIDEO_VP9_LEVEL_5:
                    *outC2 = C2Config::LEVEL_VP9_5;
                    return true;
                case V4L2_MPEG_VIDC_VIDEO_VP9_LEVEL_51:
                    *outC2 = C2Config::LEVEL_VP9_5_1;
                    return true;
                case V4L2_MPEG_VIDC_VIDEO_VP9_LEVEL_6:
                    *outC2 = C2Config::LEVEL_VP9_6;
                    return true;
                case V4L2_MPEG_VIDC_VIDEO_VP9_LEVEL_61:
                    *outC2 = C2Config::LEVEL_VP9_6_1;
                    return true;
                default:
                    return false;
            }
#endif
        case CodecType::MPEG2:
#ifdef OPENC2_MAINLINE
            switch (v4l2Lvl) {
                case V4L2_MPEG_VIDEO_MPEG2_LEVEL_LOW:
                    *outC2 = C2Config::LEVEL_MP2V_LOW;
                    return true;
                case V4L2_MPEG_VIDEO_MPEG2_LEVEL_MAIN:
                    *outC2 = C2Config::LEVEL_MP2V_MAIN;
                    return true;
                case V4L2_MPEG_VIDEO_MPEG2_LEVEL_HIGH_1440:
                    *outC2 = C2Config::LEVEL_MP2V_HIGH_1440;
                    return true;
                case V4L2_MPEG_VIDEO_MPEG2_LEVEL_HIGH:
                    *outC2 = C2Config::LEVEL_MP2V_HIGH;
                    return true;
                default:
                    return false;
            }
#else
            switch (v4l2Lvl) {
                case V4L2_MPEG_VIDC_VIDEO_MPEG2_LEVEL_0:
                    *outC2 = C2Config::LEVEL_MP2V_LOW;
                    return true;
                case V4L2_MPEG_VIDC_VIDEO_MPEG2_LEVEL_1:
                    *outC2 = C2Config::LEVEL_MP2V_MAIN;
                    return true;
                case V4L2_MPEG_VIDC_VIDEO_MPEG2_LEVEL_2:
                    *outC2 = C2Config::LEVEL_MP2V_HIGH;
                    return true;
                default:
                    return false;
            }
#endif
        case CodecType::VP8:
#ifdef OPENC2_MAINLINE
            (void)v4l2Lvl;
            return false;
#else
            if (v4l2Lvl < V4L2_MPEG_VIDC_VIDEO_VP8_VERSION_0 ||
                v4l2Lvl > V4L2_MPEG_VIDC_VIDEO_VP8_VERSION_3) return false;
            *outC2 = VendorProfileLevel::kVp8Version0 + (v4l2Lvl - V4L2_MPEG_VIDC_VIDEO_VP8_VERSION_0);
            return true;
#endif
    }
    return false;
}

static void PushUnique(std::vector<uint32_t>* vec, uint32_t val) {
    if (std::find(vec->begin(), vec->end(), val) == vec->end()) {
        vec->push_back(val);
    }
}

}  // namespace

std::vector<uint32_t> V4l2ProfileMaskToC2(CodecType type, uint32_t mask, bool disableHdr) {
    std::vector<uint32_t> out;
    for (int32_t bit = 0; bit < 32; ++bit) {
        if ((mask & (1u << bit)) == 0) continue;
        uint32_t c2Prof = 0;
        if (TranslateV4l2ProfileToC2(type, bit, &c2Prof)) {
            if (disableHdr && IsHdrProfile(c2Prof)) continue;
            PushUnique(&out, c2Prof);
        }
    }
    return out;
}

std::vector<uint32_t> V4l2LevelRangeToC2(CodecType type, int32_t maxLvl, bool hevcHighTier) {
    std::vector<uint32_t> out;
    const int32_t limit = std::min<int32_t>(maxLvl, 64);
    for (int32_t lvl = 0; lvl <= limit; ++lvl) {
        uint32_t c2Lvl = 0;
        if (TranslateV4l2LevelToC2(type, lvl, /*highTier=*/false, &c2Lvl)) {
            PushUnique(&out, c2Lvl);
        }
    }
    if ((type == CodecType::HEVC || type == CodecType::HEIC) && hevcHighTier) {
        for (int32_t lvl = 0; lvl <= limit; ++lvl) {
            uint32_t c2Lvl = 0;
            if (TranslateV4l2LevelToC2(type, lvl, /*highTier=*/true, &c2Lvl)) {
                PushUnique(&out, c2Lvl);
            }
        }
    }
    return out;
}

uint32_t ComputeMaxInputBufferSize(CodecType type,
                                   uint32_t width, uint32_t height,
                                   uint32_t maxWidth, uint32_t maxHeight,
                                   bool isSecure, bool disableHdr) {
    // Compute maximum bitstream input buffer size from frame dimensions and codec:
    // - Computes macroblocks from current picture size & max picture size.
    // - Uses compression divisor = 2 (1 for VP9, 4 for >4K), doubled when secure (SM_READ_PROTECTED).
    // - Adds 25% headroom for HEVC/VP9 10-bit/HDR unless vidc_disable_hdr is enabled.
    // - Page-aligns (4096 bytes) the resulting buffer size.
    using namespace InputBufferLimits;
    const uint32_t curMbs = ((width + kMacroblockSide - 1) / kMacroblockSide) *
                            ((height + kMacroblockSide - 1) / kMacroblockSide);
    const uint32_t maxMbs = (maxWidth * maxHeight) / kPixelsPerBlock;

    uint32_t divisor = 2u;
    uint32_t capMbs = k4kBlocks;
    if (curMbs <= k4kBlocks) {
        divisor = (type == CodecType::VP9) ? 1u : 2u;
    } else {
        divisor = 4u;
        capMbs = maxMbs;
    }

    uint32_t calcMbs = std::max<uint32_t>(kFullHdBlocks, maxMbs);
    if (capMbs <= maxMbs) {
        calcMbs = capMbs;
    }

    uint32_t effDivisor = divisor << (isSecure ? 1u : 0u);
    if (type == CodecType::HEIC) {
        effDivisor = 1u;
        calcMbs = curMbs;
    } else if (maxMbs < capMbs) {
        effDivisor = 1u;
    }

    uint64_t bytes = (static_cast<uint64_t>(calcMbs) * kYuv420BytesPerBlock) /
                     std::max<uint32_t>(1u, effDivisor);
    if (!disableHdr && (type == CodecType::HEVC || type == CodecType::VP9)) {
        bytes += (bytes >> 2);  // +25% for 10-bit / HDR streams
    }
    constexpr uint32_t kAlignmentMask = kAlignmentBytes - 1;
    return static_cast<uint32_t>((bytes + kAlignmentMask) & ~kAlignmentMask);
}

void ApplyVp8ControlRanges(HardwareCaps& caps, int32_t maxLayers, int32_t layers,
                           int32_t count, int32_t mark, int32_t mask) {
    // Generic gen3meta controls may accept writes without programming VP8.
    // Require matching codec-specific ranges, including the base layer.
    caps.maxHierPLayers = maxLayers >= 2 && maxLayers <= HardwareCaps::kVp8MaxHierPLayers &&
            layers == maxLayers
            ? static_cast<uint32_t>(maxLayers) : 0u;
    caps.maxLtrCount = count > 0 && count <= HardwareCaps::kVp8MaxLtrCount &&
            mark == count - 1 &&
            mask == (1 << count) - 1 ? static_cast<uint32_t>(count) : 0u;
}

namespace {
std::mutex gCapsCacheLock;
std::map<std::tuple<C2Component::kind_t, CodecType, bool>, HardwareCaps> gCapsCache;
}  // namespace

void ClearHardwareCapsCacheForTesting() {
    std::lock_guard<std::mutex> lk(gCapsCacheLock);
    gCapsCache.clear();
}

HardwareCaps ProbeHardwareCaps(C2Component::kind_t kind, CodecType type, bool isSecure) {
    const bool isDecoder = kind == C2Component::KIND_DECODER;
    const bool isEncoder = kind == C2Component::KIND_ENCODER;
    if (!isDecoder && !isEncoder) return {};

    const auto key = std::make_tuple(kind, type, isSecure);
    {
        std::lock_guard<std::mutex> lk(gCapsCacheLock);
        auto it = gCapsCache.find(key);
        if (it != gCapsCache.end()) {
            return it->second;
        }
    }

    HardwareCaps caps {};
    const bool disableHdr = OpenC2VendorXML::Get().disableHdr(kind);
    const bool disableEnc10Bit = isEncoder && OpenC2VendorXML::Get().encDisable10BitHevc();
    const bool filterHdrProfiles = disableHdr || disableEnc10Bit;
    const auto& ops = GetV4l2Ops();
    const V4l2NodeInfo node = V4l2Device::DiscoverNode(isDecoder);
    const std::string devPath = node.valid() ? node.path
                                             : std::string(isDecoder ? "/dev/video32" : "/dev/video33");
    const bool isMainline = (node.backend == V4l2BackendKind::MainlineVenus);
    caps.isMainlineVenus = isMainline;

    // Mainline Linux qcom-venus does not support secure (TrustZone) sessions or HEIC grid mode.
    int fd = (isMainline && (isSecure || type == CodecType::HEIC))
                 ? -1
                 : ops.openFn(devPath.c_str(), O_RDWR | O_NONBLOCK);
    const uint32_t fourcc = V4l2Device::CodecTypeToV4l2PixFmt(type);
    if (fd >= 0) {
        struct v4l2_capability vcap {};
        if (ops.ioctlFn(fd, VIDIOC_QUERYCAP, &vcap) == 0) {
            OPENC2_VERBOSE("Probed %s caps: driver=%s card=%s version=0x%x caps=0x%x",
                  devPath.c_str(), vcap.driver, vcap.card, vcap.version, vcap.capabilities);
            if (std::strcmp(reinterpret_cast<const char*>(vcap.driver), "qcom-venus") == 0) {
                caps.isMainlineVenus = true;
            }
        }

#ifndef OPENC2_MAINLINE
        if (!caps.isMainlineVenus) {
            // HEIC requires grid mode enabled before S_FMT / ENUM_FRAMESIZES on msm_vidc.
            if (isEncoder && type == CodecType::HEIC) {
                struct v4l2_control gridCtrl {};
                gridCtrl.id = V4L2_CID_MPEG_VIDC_IMG_GRID_SIZE;
                gridCtrl.value = 1;
                ops.ioctlFn(fd, VIDIOC_S_CTRL, &gridCtrl);
            }

            // Set VIDEO_SECURE before S_FMT for secure codecs.
            if (isSecure) {
                struct v4l2_control secCtrl {};
                secCtrl.id = V4L2_CID_MPEG_VIDC_VIDEO_SECURE;
                secCtrl.value = 1;
                if (ops.ioctlFn(fd, VIDIOC_S_CTRL, &secCtrl) != 0) {
                    OPENC2_WARN("VIDIOC_S_CTRL(VIDEO_SECURE) failed on %s (codec=%s, errno=%d)",
                          devPath.c_str(), V4l2Device::V4l2PixFmtName(fourcc), errno);
                }
            }
        }
#endif

        // Populate inst->capability and per-codec ctrl ranges on S_FMT of the
        // compressed port (OUTPUT_MPLANE for decoder, CAPTURE_MPLANE for encoder).
        struct v4l2_format fmt {};
        fmt.type = isDecoder ? V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE
                             : V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        fmt.fmt.pix_mp.width = (type == CodecType::HEIC) ? 512u : 320u;
        fmt.fmt.pix_mp.height = (type == CodecType::HEIC) ? 512u : 240u;
        fmt.fmt.pix_mp.pixelformat = fourcc;
        if (ops.ioctlFn(fd, VIDIOC_S_FMT, &fmt) != 0 || fmt.fmt.pix_mp.pixelformat != fourcc) {
            OPENC2_WARN("VIDIOC_S_FMT failed on %s (codec=%s, sec=%d, errno=%d)",
                  devPath.c_str(), V4l2Device::V4l2PixFmtName(fourcc), isSecure ? 1 : 0, errno);
            ops.closeFn(fd);
            fd = -1;
        }
    }

    bool menusComplete = true;
    if (fd >= 0) {
        // On mainline qcom-venus, S_FMT does not update inst->hfi_codec; only
        // REQBUFS -> vdec/venc_queue_setup -> hfi_session_init() binds the codec
        // so ENUM_FRAMESIZES and ENUM_FMT return codec-specific limits instead of H.264's.
        bool didProbeReqBufs = false;
        const uint32_t probeBufType = isDecoder ? V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE
                                                : V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        if (caps.isMainlineVenus) {
            struct v4l2_requestbuffers req {};
            req.count = 1;
            req.type = probeBufType;
            req.memory = V4L2_MEMORY_DMABUF;
            if (ops.ioctlFn(fd, VIDIOC_REQBUFS, &req) == 0) {
                didProbeReqBufs = true;
            }
        }

        struct v4l2_frmsizeenum fse {};
        fse.index = 0;
        fse.pixel_format = fourcc;
        if (ops.ioctlFn(fd, VIDIOC_ENUM_FRAMESIZES, &fse) == 0 &&
            fse.type == V4L2_FRMSIZE_TYPE_STEPWISE) {
            caps.probed = true;
            caps.minWidth = std::max<uint32_t>(16u, fse.stepwise.min_width);
            caps.maxWidth = fse.stepwise.max_width;
            caps.stepWidth = std::max<uint32_t>(2u, fse.stepwise.step_width);
            caps.minHeight = std::max<uint32_t>(16u, fse.stepwise.min_height);
            caps.maxHeight = fse.stepwise.max_height;
            caps.stepHeight = std::max<uint32_t>(2u, fse.stepwise.step_height);
        } else {
            OPENC2_WARN("VIDIOC_ENUM_FRAMESIZES failed/non-stepwise on %s (codec=%s, type=%u, errno=%d)",
                  devPath.c_str(), V4l2Device::V4l2PixFmtName(fourcc), fse.type, errno);
        }

        // Check whether mainline Venus exposes 10-bit capture formats (P010 / QC10C)
        // for HEVC decoder profile synthesis (vdec_ctrls.c has no HEVC_PROFILE ctrl).
        bool mainlineHas10BitCap = false;
        if (caps.isMainlineVenus && isDecoder && type == CodecType::HEVC) {
            struct v4l2_fmtdesc fdsc {};
            fdsc.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
            for (fdsc.index = 0; ops.ioctlFn(fd, VIDIOC_ENUM_FMT, &fdsc) == 0; ++fdsc.index) {
                if (fdsc.pixelformat == V4L2_PIX_FMT_P010 ||
                    fdsc.pixelformat == V4L2_PIX_FMT_QC10C) {
                    mainlineHas10BitCap = true;
                    break;
                }
            }
        }

        if (didProbeReqBufs) {
            struct v4l2_requestbuffers req {};
            req.count = 0;
            req.type = probeBufType;
            req.memory = V4L2_MEMORY_DMABUF;
            ops.ioctlFn(fd, VIDIOC_REQBUFS, &req);
        }

        auto queryCtrl = [&](uint32_t cid, struct v4l2_queryctrl* outQc) -> bool {
            struct v4l2_queryctrl qc {};
            qc.id = cid;
            if (ops.ioctlFn(fd, VIDIOC_QUERYCTRL, &qc) == 0 && !(qc.flags & V4L2_CTRL_FLAG_DISABLED)) {
                if (outQc) *outQc = qc;
                return true;
            }
            return false;
        };

        auto queryRange = [&](uint32_t cid, int32_t* outMin, int32_t* outMax) -> bool {
            struct v4l2_queryctrl qc {};
            if (queryCtrl(cid, &qc)) {
                if (outMin) *outMin = qc.minimum;
                if (outMax) *outMax = qc.maximum;
                return true;
            }
            return false;
        };

        // Probe optional control support (msm_vidc private controls are skipped on mainline Venus).
#ifndef OPENC2_MAINLINE
        if (!caps.isMainlineVenus) {
            caps.hasOperatingRate = queryCtrl(V4L2_CID_MPEG_VIDC_VIDEO_OPERATING_RATE, nullptr);
            if (isDecoder) {
                caps.hasLowLatencyHint = queryCtrl(V4L2_CID_MPEG_VIDC_VIDEO_LOWLATENCY_HINT, nullptr);
                caps.hasBufferSizeLimit = queryCtrl(V4L2_CID_MPEG_VIDC_VIDEO_BUFFER_SIZE_LIMIT, nullptr);
            } else if (isEncoder) {
                caps.hasBitrateSavings = queryCtrl(V4L2_CID_MPEG_VIDC_VENC_BITRATE_SAVINGS, nullptr);
                caps.hasVpeCscCustomMatrix = queryCtrl(V4L2_CID_MPEG_VIDC_VIDEO_VPE_CSC_CUSTOM_MATRIX, nullptr);
            }
        }
#endif

        const auto readMenu = [&, fd](uint32_t id, int32_t* defaultIndex = nullptr) {
            bool complete = true;
            auto values = ReadCodecMenu(id, [&ops, fd](unsigned long request, void* arg) {
                return ops.ioctlFn(fd, request, arg);
            }, complete, defaultIndex);
            if (!complete) {
                OPENC2_WARN("Incomplete codec menu 0x%x on %s", id, devPath.c_str());
                menusComplete = false;
            }
            return values;
        };
        uint32_t profCid = 0, lvlCid = 0;
        if (type == CodecType::AVC) {
            profCid = V4L2_CID_MPEG_VIDEO_H264_PROFILE;
            lvlCid = V4L2_CID_MPEG_VIDEO_H264_LEVEL;
        } else if (type == CodecType::HEVC || type == CodecType::HEIC) {
            if (!caps.isMainlineVenus || isEncoder) {
                profCid = V4L2_CID_MPEG_VIDEO_HEVC_PROFILE;
                lvlCid = V4L2_CID_MPEG_VIDEO_HEVC_LEVEL;
            }
        } else if (type == CodecType::VP9) {
            profCid = V4L2_CID_MPEG_VIDEO_VP9_PROFILE;
#ifdef OPENC2_MAINLINE
            lvlCid = V4L2_CID_MPEG_VIDEO_VP9_LEVEL;
#else
            lvlCid = caps.isMainlineVenus ? V4L2_CID_MPEG_VIDEO_VP9_LEVEL
                                          : V4L2_CID_MPEG_VIDC_VIDEO_VP9_LEVEL;
#endif
        } else if (type == CodecType::MPEG2) {
            if (!caps.isMainlineVenus || isEncoder) {
#ifdef OPENC2_MAINLINE
                profCid = V4L2_CID_MPEG_VIDEO_MPEG2_PROFILE;
                lvlCid = V4L2_CID_MPEG_VIDEO_MPEG2_LEVEL;
#else
                profCid = caps.isMainlineVenus ? V4L2_CID_MPEG_VIDEO_MPEG2_PROFILE
                                               : V4L2_CID_MPEG_VIDC_VIDEO_MPEG2_PROFILE;
                lvlCid = caps.isMainlineVenus ? V4L2_CID_MPEG_VIDEO_MPEG2_LEVEL
                                              : V4L2_CID_MPEG_VIDC_VIDEO_MPEG2_LEVEL;
#endif
            }
        } else if (type == CodecType::VP8) {
            profCid = V4L2_CID_MPEG_VIDEO_VP8_PROFILE;
#ifdef OPENC2_MAINLINE
            lvlCid = 0u;
#else
            lvlCid = caps.isMainlineVenus ? 0u : V4L2_CID_MPEG_VIDC_VIDEO_VP8_PROFILE_LEVEL;
#endif
        }

        int32_t defaultIndex = -1;
        if (profCid) {
            const auto profiles = readMenu(profCid, &defaultIndex);
            uint32_t driverDefault;
            if (TranslateV4l2ProfileToC2(type, defaultIndex, &driverDefault) &&
                !(filterHdrProfiles && IsHdrProfile(driverDefault))) {
                caps.defaultProfile = driverDefault;
            }
            for (int32_t index : profiles) {
                uint32_t profile;
                if (!TranslateV4l2ProfileToC2(type, index, &profile) ||
                    (filterHdrProfiles && IsHdrProfile(profile))) continue;
                PushUnique(&caps.supportedProfiles, profile);
            }
        }

        const bool hevc = type == CodecType::HEVC || type == CodecType::HEIC;
        std::vector<int32_t> tiers;
        if (hevc && (!caps.isMainlineVenus || isEncoder)) {
            tiers = readMenu(V4L2_CID_MPEG_VIDEO_HEVC_TIER);
            caps.hasHevcTier = !tiers.empty();
            if (tiers.empty() && caps.isMainlineVenus) {
                tiers.push_back(V4L2_MPEG_VIDEO_HEVC_TIER_MAIN);
            }
        } else {
            tiers.push_back(V4L2_MPEG_VIDEO_HEVC_TIER_MAIN);
        }
        if (lvlCid && !tiers.empty()) {
            const auto levels = readMenu(lvlCid);
            for (int32_t tier : tiers) {
                if (tier != V4L2_MPEG_VIDEO_HEVC_TIER_MAIN &&
                    tier != V4L2_MPEG_VIDEO_HEVC_TIER_HIGH) continue;
                for (int32_t index : levels) {
                    uint32_t level;
                    if (TranslateV4l2LevelToC2(type, index,
                                              tier == V4L2_MPEG_VIDEO_HEVC_TIER_HIGH, &level)) {
                        PushUnique(&caps.supportedLevels, level);
                    }
                }
            }
        }
        [[maybe_unused]] const bool hevcHighTier =
                std::find(tiers.begin(), tiers.end(), V4L2_MPEG_VIDEO_HEVC_TIER_HIGH) != tiers.end();

        // Mainline qcom-venus vdec_ctrls.c does not register HEVC or MPEG2 profile/level
        // menu controls. Synthesize standard supported sets so MediaCodecInfo exposes
        // valid profileLevels instead of empty lists.
        if (caps.isMainlineVenus && isDecoder) {
            if (type == CodecType::HEVC && caps.supportedProfiles.empty()) {
                caps.defaultProfile = C2Config::PROFILE_HEVC_MAIN;
                PushUnique(&caps.supportedProfiles, C2Config::PROFILE_HEVC_MAIN);
                PushUnique(&caps.supportedProfiles, C2Config::PROFILE_HEVC_MAIN_STILL);
                if (!filterHdrProfiles && mainlineHas10BitCap) {
                    PushUnique(&caps.supportedProfiles, C2Config::PROFILE_HEVC_MAIN_10);
                }
                const int32_t maxHevcLvl = (caps.maxWidth > 4096u || caps.maxHeight > 2176u)
                                               ? V4L2_MPEG_VIDEO_HEVC_LEVEL_6_1
                                               : V4L2_MPEG_VIDEO_HEVC_LEVEL_5_1;
                caps.supportedLevels = V4l2LevelRangeToC2(CodecType::HEVC, maxHevcLvl,
                                                          /*hevcHighTier=*/true);
            } else if (type == CodecType::MPEG2 && caps.supportedProfiles.empty()) {
                caps.defaultProfile = C2Config::PROFILE_MP2V_MAIN;
                PushUnique(&caps.supportedProfiles, C2Config::PROFILE_MP2V_SIMPLE);
                PushUnique(&caps.supportedProfiles, C2Config::PROFILE_MP2V_MAIN);
                PushUnique(&caps.supportedProfiles, C2Config::PROFILE_MP2V_HIGH);
                caps.supportedLevels = V4l2LevelRangeToC2(CodecType::MPEG2,
                                                          V4L2_MPEG_VIDEO_MPEG2_LEVEL_HIGH,
                                                          /*hevcHighTier=*/false);
            }
        }

        if (isEncoder) {
            int32_t lo = 0, hi = 0;
            if (queryRange(V4L2_CID_MPEG_VIDEO_BITRATE, &lo, &hi) && hi > 0) {
                caps.minBitrate = static_cast<uint32_t>(std::max<int32_t>(1, lo));
                caps.maxBitrate = static_cast<uint32_t>(hi);
            }
            if (type == CodecType::AVC || type == CodecType::HEVC) {
#ifdef OPENC2_MAINLINE
                const uint32_t ltrCid = V4L2_CID_MPEG_VIDEO_LTR_COUNT;
#else
                const uint32_t ltrCid = caps.isMainlineVenus ? V4L2_CID_MPEG_VIDEO_LTR_COUNT
                                                             : V4L2_CID_MPEG_VIDC_VIDEO_LTRCOUNT;
#endif
                if (queryRange(ltrCid, &lo, &hi) && hi > 0) {
                    caps.maxLtrCount = static_cast<uint32_t>(hi);
                }
                if (queryRange(V4L2_CID_MPEG_VIDEO_B_FRAMES, &lo, &hi) && hi > 0) {
                    caps.maxBFrames = static_cast<uint32_t>(hi);
                }
                if (queryRange(V4L2_CID_MPEG_VIDEO_MULTI_SLICE_MAX_MB, &lo, &hi) && hi > 0) {
                    caps.maxSliceMB = static_cast<uint32_t>(hi);
                }
                if (queryRange(V4L2_CID_MPEG_VIDEO_MULTI_SLICE_MAX_BYTES, &lo, &hi) && hi > 0) {
                    caps.minSliceBytes = static_cast<uint32_t>(std::max(1, lo));
                    caps.maxSliceBytes = static_cast<uint32_t>(hi);
                }
            }
            if (type == CodecType::AVC || type == CodecType::HEVC ||
                type == CodecType::HEIC || type == CodecType::VP8) {
                if (caps.isMainlineVenus) {
                    uint32_t minQpCid = V4L2_CID_MPEG_VIDEO_H264_MIN_QP;
                    uint32_t maxQpCid = V4L2_CID_MPEG_VIDEO_H264_MAX_QP;
                    if (type == CodecType::HEVC || type == CodecType::HEIC) {
                        minQpCid = V4L2_CID_MPEG_VIDEO_HEVC_MIN_QP;
                        maxQpCid = V4L2_CID_MPEG_VIDEO_HEVC_MAX_QP;
                    } else if (type == CodecType::VP8) {
                        minQpCid = V4L2_CID_MPEG_VIDEO_VPX_MIN_QP;
                        maxQpCid = V4L2_CID_MPEG_VIDEO_VPX_MAX_QP;
                    }
                    if (queryRange(minQpCid, &lo, &hi)) caps.minQp = lo;
                    if (queryRange(maxQpCid, &lo, &hi) && hi > 0) caps.maxQp = hi;
                } else {
                    // msm_venc packs per-frame-type QP ranges into a single 32-bit control:
                    // V4L2_CID_MPEG_VIDEO_HEVC_MIN_QP / MAX_QP uniformly across codecs.
                    if (queryRange(V4L2_CID_MPEG_VIDEO_HEVC_MIN_QP, &lo, &hi)) {
                        caps.minQp = lo & UINT8_MAX;
                    }
                    if (queryRange(V4L2_CID_MPEG_VIDEO_HEVC_MAX_QP, &lo, &hi) && hi > 0) {
                        // Some VIDC drivers return the packed control's full storage
                        // range for every codec. Only VP8 uses that full range.
                        if (hi != HardwareCaps::kPackedQpMax || type == CodecType::VP8) {
                            caps.maxQp = hi & UINT8_MAX;
                        }
                    }
                }
            }
            if (caps.isMainlineVenus) {
                if (type == CodecType::AVC &&
                    queryRange(V4L2_CID_MPEG_VIDEO_H264_HIERARCHICAL_CODING_LAYER, &lo, &hi) &&
                    hi >= 0) {
                    caps.maxHierPLayers = static_cast<uint32_t>(hi);
                }
            }
#ifndef OPENC2_MAINLINE
            else if (type == CodecType::AVC || type == CodecType::HEVC ||
                     type == CodecType::VP8) {
                if (queryRange(V4L2_CID_MPEG_VIDC_VIDEO_HEVC_MAX_HIER_CODING_LAYER, &lo, &hi) && hi >= 0) {
                    caps.maxHierPLayers = static_cast<uint32_t>(hi);
                }
            }
#endif
        }

#ifndef OPENC2_MAINLINE
        if (!caps.isMainlineVenus && isEncoder && type == CodecType::VP8) {
            auto maximum = [&](uint32_t id) {
                int32_t value;
                return queryRange(id, nullptr, &value) ? value : -1;
            };
            const int32_t layers = caps.maxHierPLayers > 1 && caps.maxHierPLayers <= 4
                    ? maximum(V4L2_CID_MPEG_VIDEO_HEVC_HIER_CODING_LAYER) : -1;
            const int32_t count = maximum(V4L2_CID_MPEG_VIDC_VIDEO_LTRCOUNT);
            const bool hasLtr = count > 0 && count <= 2;
            ApplyVp8ControlRanges(caps, caps.maxHierPLayers, layers, count,
                    hasLtr ? maximum(V4L2_CID_MPEG_VIDC_VIDEO_MARKLTRFRAME) : -1,
                    hasLtr ? maximum(V4L2_CID_MPEG_VIDC_VIDEO_USELTRFRAME) : -1);
        }
#endif

        if (!caps.isMainlineVenus && isEncoder && type == CodecType::HEVC && caps.maxHierPLayers > 1) {
            struct v4l2_querymenu menu {};
            menu.id = V4L2_CID_MPEG_VIDEO_HEVC_HIER_CODING_TYPE;
            menu.index = V4L2_MPEG_VIDEO_HEVC_HIERARCHICAL_CODING_B;
            if (ops.ioctlFn(fd, VIDIOC_QUERYMENU, &menu) == 0) {
                caps.maxHierBLayers = std::min(2u, caps.maxHierPLayers - 1);
            }
        }

        const bool legacyUbwcCompat =
            !caps.isMainlineVenus && isDecoder &&
            ((type == CodecType::MPEG2 && OpenC2VendorXML::Get().decMpeg2UbwcOnly()) ||
             (type == CodecType::VP8 && OpenC2VendorXML::Get().decVp8LegacyOnly()));
        const bool legacyEncNo10Bit =
            !caps.isMainlineVenus && isEncoder &&
            (type == CodecType::HEVC || type == CodecType::HEIC) && disableEnc10Bit;
        if (legacyUbwcCompat) {
            OPENC2_INFO("Probed %s (%s%s codec=%s): %ux%u..%ux%u profs=%zu lvls=%zu (highTier=%d) "
                  "[compat: legacy firmware PRIMARY NV12_UBWC + C2D readback]",
                  devPath.c_str(), isDecoder ? "dec" : "enc", isSecure ? "/sec" : "",
                  V4l2Device::V4l2PixFmtName(fourcc),
                  caps.minWidth, caps.minHeight, caps.maxWidth, caps.maxHeight,
                  caps.supportedProfiles.size(), caps.supportedLevels.size(), hevcHighTier ? 1 : 0);
        } else if (legacyEncNo10Bit) {
            OPENC2_INFO("Probed %s (%s%s codec=%s): %ux%u..%ux%u profs=%zu lvls=%zu (highTier=%d) "
                  "[compat: 10-bit HEVC encoder disabled via vidc_enc_disable_10bit_hevc]",
                  devPath.c_str(), isDecoder ? "dec" : "enc", isSecure ? "/sec" : "",
                  V4l2Device::V4l2PixFmtName(fourcc),
                  caps.minWidth, caps.minHeight, caps.maxWidth, caps.maxHeight,
                  caps.supportedProfiles.size(), caps.supportedLevels.size(), hevcHighTier ? 1 : 0);
        } else {
            OPENC2_DLOG(Caps, "Probed %s (%s%s codec=%s backend=%s board=%s): %ux%u..%ux%u profs=%zu lvls=%zu (highTier=%d)",
                  devPath.c_str(), isDecoder ? "dec" : "enc", isSecure ? "/sec" : "",
                  V4l2Device::V4l2PixFmtName(fourcc),
                  caps.isMainlineVenus ? "mainline-venus" : "msm-vidc",
                  OpenC2Platform::BoardPlatform().c_str(),
                  caps.minWidth, caps.minHeight, caps.maxWidth, caps.maxHeight,
                  caps.supportedProfiles.size(), caps.supportedLevels.size(), hevcHighTier ? 1 : 0);
        }
        ops.closeFn(fd);
    } else {
        OPENC2_DEBUG("Device %s unavailable (codec=%s, errno=%d); using fallback caps",
              devPath.c_str(), V4l2Device::V4l2PixFmtName(fourcc), errno);
    }

    // Fallback bounds only when /dev/video* is unavailable (e.g. host unit tests) or a query omits them.
    if (caps.minWidth == 0) caps.minWidth = HardwareCaps::kFallbackMinDimension;
    if (caps.maxWidth == 0) caps.maxWidth = HardwareCaps::kFallbackMaxDimension;
    if (caps.stepWidth == 0) caps.stepWidth = HardwareCaps::kFallbackDimensionStep;
    if (caps.minHeight == 0) caps.minHeight = HardwareCaps::kFallbackMinDimension;
    if (caps.maxHeight == 0) caps.maxHeight = HardwareCaps::kFallbackMaxDimension;
    if (caps.stepHeight == 0) caps.stepHeight = HardwareCaps::kFallbackDimensionStep;
    if (isEncoder) {
        if (caps.minBitrate == 0) caps.minBitrate = 1;
        if (caps.maxBitrate == 0) caps.maxBitrate = HardwareCaps::kFallbackMaxBitrate;
        if (caps.maxQp == 0) caps.maxQp = HardwareCaps::kFallbackMaxQp;
    }
    if (!caps.isMainlineVenus) {
        OpenC2Platform::ApplyPlatformCaps(caps, kind, type);
    }
    if (isEncoder && caps.minQp > caps.maxQp) caps.minQp = 0;
    {
        std::lock_guard<std::mutex> lk(gCapsCacheLock);
        if (caps.probed && menusComplete) gCapsCache[key] = caps;
    }
    return caps;
}

}  // namespace openc2
