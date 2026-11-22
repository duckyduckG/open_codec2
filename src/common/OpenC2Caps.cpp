/*
 * Copyright (C) 2026 Aman <duckyduckg65@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND.
 * See LICENSE for the full license text.
 */

#define LOG_TAG "OpenC2Caps"

#include "OpenC2Caps.h"

#include <cerrno>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <log/log.h>
#ifdef VIDC_MSMNILE_HEADER
#include <vidc_gen3meta/media/msm_vidc_utils.h>
#else
#include <vidc/media/msm_vidc_utils.h>
#endif
#include <sys/ioctl.h>
#include <unistd.h>

#include <algorithm>
#include <cstring>
#include <map>
#include <mutex>
#include <tuple>
#include <utility>
#include <vector>

#include "OpenC2PlatformConfig.h"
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
                default: return false;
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
                default: return false;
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
                default: return false;
            }
        case CodecType::MPEG2:
            switch (v4l2Prof) {
                case V4L2_MPEG_VIDC_VIDEO_MPEG2_PROFILE_SIMPLE:
                    *outC2 = C2Config::PROFILE_MP2V_SIMPLE; return true;
                case V4L2_MPEG_VIDC_VIDEO_MPEG2_PROFILE_MAIN:
                    *outC2 = C2Config::PROFILE_MP2V_MAIN; return true;
                case V4L2_MPEG_VIDC_VIDEO_MPEG2_PROFILE_HIGH:
                    *outC2 = C2Config::PROFILE_MP2V_HIGH; return true;
                default: return false;
            }
        case CodecType::VP8:
            switch (v4l2Prof) {
                case V4L2_MPEG_VIDEO_VP8_PROFILE_0: *outC2 = C2Config::PROFILE_VP8_0; return true;
                case V4L2_MPEG_VIDEO_VP8_PROFILE_1: *outC2 = C2Config::PROFILE_VP8_1; return true;
                case V4L2_MPEG_VIDEO_VP8_PROFILE_2: *outC2 = C2Config::PROFILE_VP8_2; return true;
                case V4L2_MPEG_VIDEO_VP8_PROFILE_3: *outC2 = C2Config::PROFILE_VP8_3; return true;
                default: return false;
            }
    }
    return false;
}

static bool TranslateV4l2LevelToC2(CodecType type, int32_t v4l2Lvl, bool highTier, uint32_t* outC2) {
    switch (type) {
        case CodecType::AVC:
            switch (v4l2Lvl) {
                case V4L2_MPEG_VIDEO_H264_LEVEL_1_0: *outC2 = C2Config::LEVEL_AVC_1;   return true;
                case V4L2_MPEG_VIDEO_H264_LEVEL_1B:  *outC2 = C2Config::LEVEL_AVC_1B;  return true;
                case V4L2_MPEG_VIDEO_H264_LEVEL_1_1: *outC2 = C2Config::LEVEL_AVC_1_1; return true;
                case V4L2_MPEG_VIDEO_H264_LEVEL_1_2: *outC2 = C2Config::LEVEL_AVC_1_2; return true;
                case V4L2_MPEG_VIDEO_H264_LEVEL_1_3: *outC2 = C2Config::LEVEL_AVC_1_3; return true;
                case V4L2_MPEG_VIDEO_H264_LEVEL_2_0: *outC2 = C2Config::LEVEL_AVC_2;   return true;
                case V4L2_MPEG_VIDEO_H264_LEVEL_2_1: *outC2 = C2Config::LEVEL_AVC_2_1; return true;
                case V4L2_MPEG_VIDEO_H264_LEVEL_2_2: *outC2 = C2Config::LEVEL_AVC_2_2; return true;
                case V4L2_MPEG_VIDEO_H264_LEVEL_3_0: *outC2 = C2Config::LEVEL_AVC_3;   return true;
                case V4L2_MPEG_VIDEO_H264_LEVEL_3_1: *outC2 = C2Config::LEVEL_AVC_3_1; return true;
                case V4L2_MPEG_VIDEO_H264_LEVEL_3_2: *outC2 = C2Config::LEVEL_AVC_3_2; return true;
                case V4L2_MPEG_VIDEO_H264_LEVEL_4_0: *outC2 = C2Config::LEVEL_AVC_4;   return true;
                case V4L2_MPEG_VIDEO_H264_LEVEL_4_1: *outC2 = C2Config::LEVEL_AVC_4_1; return true;
                case V4L2_MPEG_VIDEO_H264_LEVEL_4_2: *outC2 = C2Config::LEVEL_AVC_4_2; return true;
                case V4L2_MPEG_VIDEO_H264_LEVEL_5_0: *outC2 = C2Config::LEVEL_AVC_5;   return true;
                case V4L2_MPEG_VIDEO_H264_LEVEL_5_1: *outC2 = C2Config::LEVEL_AVC_5_1; return true;
                case V4L2_MPEG_VIDEO_H264_LEVEL_5_2: *outC2 = C2Config::LEVEL_AVC_5_2; return true;
                case V4L2_MPEG_VIDEO_H264_LEVEL_6_0: *outC2 = C2Config::LEVEL_AVC_6;   return true;
                case V4L2_MPEG_VIDEO_H264_LEVEL_6_1: *outC2 = C2Config::LEVEL_AVC_6_1; return true;
                case V4L2_MPEG_VIDEO_H264_LEVEL_6_2: *outC2 = C2Config::LEVEL_AVC_6_2; return true;
                default: return false;
            }
        case CodecType::HEVC:
        case CodecType::HEIC:
            if (!highTier) {
                switch (v4l2Lvl) {
                    case V4L2_MPEG_VIDEO_HEVC_LEVEL_1:   *outC2 = C2Config::LEVEL_HEVC_MAIN_1;   return true;
                    case V4L2_MPEG_VIDEO_HEVC_LEVEL_2:   *outC2 = C2Config::LEVEL_HEVC_MAIN_2;   return true;
                    case V4L2_MPEG_VIDEO_HEVC_LEVEL_2_1: *outC2 = C2Config::LEVEL_HEVC_MAIN_2_1; return true;
                    case V4L2_MPEG_VIDEO_HEVC_LEVEL_3:   *outC2 = C2Config::LEVEL_HEVC_MAIN_3;   return true;
                    case V4L2_MPEG_VIDEO_HEVC_LEVEL_3_1: *outC2 = C2Config::LEVEL_HEVC_MAIN_3_1; return true;
                    case V4L2_MPEG_VIDEO_HEVC_LEVEL_4:   *outC2 = C2Config::LEVEL_HEVC_MAIN_4;   return true;
                    case V4L2_MPEG_VIDEO_HEVC_LEVEL_4_1: *outC2 = C2Config::LEVEL_HEVC_MAIN_4_1; return true;
                    case V4L2_MPEG_VIDEO_HEVC_LEVEL_5:   *outC2 = C2Config::LEVEL_HEVC_MAIN_5;   return true;
                    case V4L2_MPEG_VIDEO_HEVC_LEVEL_5_1: *outC2 = C2Config::LEVEL_HEVC_MAIN_5_1; return true;
                    case V4L2_MPEG_VIDEO_HEVC_LEVEL_5_2: *outC2 = C2Config::LEVEL_HEVC_MAIN_5_2; return true;
                    case V4L2_MPEG_VIDEO_HEVC_LEVEL_6:   *outC2 = C2Config::LEVEL_HEVC_MAIN_6;   return true;
                    case V4L2_MPEG_VIDEO_HEVC_LEVEL_6_1: *outC2 = C2Config::LEVEL_HEVC_MAIN_6_1; return true;
                    case V4L2_MPEG_VIDEO_HEVC_LEVEL_6_2: *outC2 = C2Config::LEVEL_HEVC_MAIN_6_2; return true;
                    default: return false;
                }
            } else {
                switch (v4l2Lvl) {
                    case V4L2_MPEG_VIDEO_HEVC_LEVEL_4:   *outC2 = C2Config::LEVEL_HEVC_HIGH_4;   return true;
                    case V4L2_MPEG_VIDEO_HEVC_LEVEL_4_1: *outC2 = C2Config::LEVEL_HEVC_HIGH_4_1; return true;
                    case V4L2_MPEG_VIDEO_HEVC_LEVEL_5:   *outC2 = C2Config::LEVEL_HEVC_HIGH_5;   return true;
                    case V4L2_MPEG_VIDEO_HEVC_LEVEL_5_1: *outC2 = C2Config::LEVEL_HEVC_HIGH_5_1; return true;
                    case V4L2_MPEG_VIDEO_HEVC_LEVEL_5_2: *outC2 = C2Config::LEVEL_HEVC_HIGH_5_2; return true;
                    case V4L2_MPEG_VIDEO_HEVC_LEVEL_6:   *outC2 = C2Config::LEVEL_HEVC_HIGH_6;   return true;
                    case V4L2_MPEG_VIDEO_HEVC_LEVEL_6_1: *outC2 = C2Config::LEVEL_HEVC_HIGH_6_1; return true;
                    case V4L2_MPEG_VIDEO_HEVC_LEVEL_6_2: *outC2 = C2Config::LEVEL_HEVC_HIGH_6_2; return true;
                    default: return false;
                }
            }
        case CodecType::VP9:
            switch (v4l2Lvl) {
                case V4L2_MPEG_VIDC_VIDEO_VP9_LEVEL_1:  *outC2 = C2Config::LEVEL_VP9_1;   return true;
                case V4L2_MPEG_VIDC_VIDEO_VP9_LEVEL_11: *outC2 = C2Config::LEVEL_VP9_1_1; return true;
                case V4L2_MPEG_VIDC_VIDEO_VP9_LEVEL_2:  *outC2 = C2Config::LEVEL_VP9_2;   return true;
                case V4L2_MPEG_VIDC_VIDEO_VP9_LEVEL_21: *outC2 = C2Config::LEVEL_VP9_2_1; return true;
                case V4L2_MPEG_VIDC_VIDEO_VP9_LEVEL_3:  *outC2 = C2Config::LEVEL_VP9_3;   return true;
                case V4L2_MPEG_VIDC_VIDEO_VP9_LEVEL_31: *outC2 = C2Config::LEVEL_VP9_3_1; return true;
                case V4L2_MPEG_VIDC_VIDEO_VP9_LEVEL_4:  *outC2 = C2Config::LEVEL_VP9_4;   return true;
                case V4L2_MPEG_VIDC_VIDEO_VP9_LEVEL_41: *outC2 = C2Config::LEVEL_VP9_4_1; return true;
                case V4L2_MPEG_VIDC_VIDEO_VP9_LEVEL_5:  *outC2 = C2Config::LEVEL_VP9_5;   return true;
                case V4L2_MPEG_VIDC_VIDEO_VP9_LEVEL_51: *outC2 = C2Config::LEVEL_VP9_5_1; return true;
                case V4L2_MPEG_VIDC_VIDEO_VP9_LEVEL_6:  *outC2 = C2Config::LEVEL_VP9_6;   return true;
                case V4L2_MPEG_VIDC_VIDEO_VP9_LEVEL_61: *outC2 = C2Config::LEVEL_VP9_6_1; return true;
                default: return false;
            }
        case CodecType::MPEG2:
            switch (v4l2Lvl) {
                case V4L2_MPEG_VIDC_VIDEO_MPEG2_LEVEL_0: *outC2 = C2Config::LEVEL_MP2V_LOW;  return true;
                case V4L2_MPEG_VIDC_VIDEO_MPEG2_LEVEL_1: *outC2 = C2Config::LEVEL_MP2V_MAIN; return true;
                case V4L2_MPEG_VIDC_VIDEO_MPEG2_LEVEL_2: *outC2 = C2Config::LEVEL_MP2V_HIGH; return true;
                default: return false;
            }
        case CodecType::VP8:
            *outC2 = C2Config::LEVEL_UNUSED;
            return true;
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
    if (type == CodecType::VP8 && out.empty()) {
        out.push_back(C2Config::PROFILE_VP8_0);
    }
    return out;
}

std::vector<uint32_t> V4l2LevelRangeToC2(CodecType type, int32_t maxLvl, bool hevcHighTier) {
    std::vector<uint32_t> out;
    if (type == CodecType::VP8) {
        out.push_back(C2Config::LEVEL_UNUSED);
        return out;
    }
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
    const uint32_t curMbs = ((width + 15u) >> 4) * ((height + 15u) >> 4);
    const uint32_t maxMbs = (maxWidth * maxHeight) >> 8;

    uint32_t divisor = 2u;
    uint32_t capMbs = 0x9000u;  // 36864 MBs (4096x2304)
    if (curMbs <= 0x9000u) {
        divisor = (type == CodecType::VP9) ? 1u : 2u;
    } else {
        divisor = 4u;
        capMbs = maxMbs;
    }

    uint32_t calcMbs = std::max<uint32_t>(0x1fe0u /* 1920x1088 */, maxMbs);
    if (capMbs <= maxMbs) {
        calcMbs = capMbs;
    }

    uint32_t effDivisor = divisor << (isSecure ? 1u : 0u);
    if (type == CodecType::HEIC) {
        effDivisor = 1u;
        calcMbs = std::max<uint32_t>(0x1fe0u, curMbs);
    } else if (maxMbs < capMbs) {
        effDivisor = 1u;
    }

    uint64_t bytes = (static_cast<uint64_t>(calcMbs) * 384u) / std::max<uint32_t>(1u, effDivisor);
    if (!disableHdr && (type == CodecType::HEVC || type == CodecType::VP9)) {
        bytes += (bytes >> 2);  // +25% for 10-bit / HDR streams
    }
    return static_cast<uint32_t>((bytes + 0xfffu) & ~0xfffu);
}

HardwareCaps ProbeHardwareCaps(bool isDecoder, CodecType type, bool isSecure) {
    static std::mutex sCacheLock;
    static std::map<std::tuple<bool, CodecType, bool>, HardwareCaps> sCache;
    const auto key = std::make_tuple(isDecoder, type, isSecure);
    {
        std::lock_guard<std::mutex> lk(sCacheLock);
        auto it = sCache.find(key);
        if (it != sCache.end()) {
            return it->second;
        }
    }

    HardwareCaps caps {};
    const bool disableHdr = OpenC2PlatformConfig::Get().disableHdr(isDecoder);
    const bool disableEnc10Bit = !isDecoder && OpenC2PlatformConfig::Get().encDisable10BitHevc();
    const bool filterHdrProfiles = disableHdr || disableEnc10Bit;
    const char* devPath = isDecoder ? "/dev/video32" : "/dev/video33";
    int fd = ::open(devPath, O_RDWR | O_NONBLOCK);
    const uint32_t fourcc = V4l2Device::CodecTypeToV4l2PixFmt(type);
    if (fd >= 0) {
        struct v4l2_capability vcap {};
        if (::ioctl(fd, VIDIOC_QUERYCAP, &vcap) == 0) {
            ALOGV("Probed %s caps: driver=%s card=%s version=0x%x caps=0x%x",
                  devPath, vcap.driver, vcap.card, vcap.version, vcap.capabilities);
        }

        // HEIC requires grid mode enabled before S_FMT / ENUM_FRAMESIZES.
        if (!isDecoder && type == CodecType::HEIC) {
            struct v4l2_control gridCtrl {};
            gridCtrl.id = V4L2_CID_MPEG_VIDC_IMG_GRID_SIZE;
            gridCtrl.value = 1;
            ::ioctl(fd, VIDIOC_S_CTRL, &gridCtrl);
        }

        // Set VIDEO_SECURE before S_FMT for secure codecs.
        if (isSecure) {
            struct v4l2_control secCtrl {};
            secCtrl.id = V4L2_CID_MPEG_VIDC_VIDEO_SECURE;
            secCtrl.value = 1;
            if (::ioctl(fd, VIDIOC_S_CTRL, &secCtrl) != 0) {
                ALOGW("VIDIOC_S_CTRL(VIDEO_SECURE) failed on %s (codec=%s, errno=%d)",
                      devPath, V4l2Device::V4l2PixFmtName(fourcc), errno);
            }
        }

        // msm_vidc populates inst->capability and per-codec ctrl ranges on S_FMT of the
        // compressed port (OUTPUT_MPLANE for decoder, CAPTURE_MPLANE for encoder).
        struct v4l2_format fmt {};
        fmt.type = isDecoder ? V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE
                             : V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        fmt.fmt.pix_mp.width = (type == CodecType::HEIC) ? 512u : 320u;
        fmt.fmt.pix_mp.height = (type == CodecType::HEIC) ? 512u : 240u;
        fmt.fmt.pix_mp.pixelformat = fourcc;
        if (::ioctl(fd, VIDIOC_S_FMT, &fmt) != 0) {
            ALOGW("VIDIOC_S_FMT failed on %s (codec=%s, sec=%d, errno=%d)",
                  devPath, V4l2Device::V4l2PixFmtName(fourcc), isSecure ? 1 : 0, errno);
        }

        struct v4l2_frmsizeenum fse {};
        fse.index = 0;
        fse.pixel_format = fourcc;
        if (::ioctl(fd, VIDIOC_ENUM_FRAMESIZES, &fse) == 0 &&
            fse.type == V4L2_FRMSIZE_TYPE_STEPWISE) {
            caps.probed = true;
            caps.minWidth = std::max<uint32_t>(16u, fse.stepwise.min_width);
            caps.maxWidth = fse.stepwise.max_width;
            caps.stepWidth = std::max<uint32_t>(2u, fse.stepwise.step_width);
            caps.minHeight = std::max<uint32_t>(16u, fse.stepwise.min_height);
            caps.maxHeight = fse.stepwise.max_height;
            caps.stepHeight = std::max<uint32_t>(2u, fse.stepwise.step_height);
        } else {
            ALOGW("VIDIOC_ENUM_FRAMESIZES failed/non-stepwise on %s (codec=%s, type=%u, errno=%d)",
                  devPath, V4l2Device::V4l2PixFmtName(fourcc), fse.type, errno);
        }

        auto queryCtrl = [&](uint32_t cid, struct v4l2_queryctrl* outQc) -> bool {
            struct v4l2_queryctrl qc {};
            qc.id = cid;
            if (::ioctl(fd, VIDIOC_QUERYCTRL, &qc) == 0) {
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

        // Probe optional control support so legacy vidc kernels gracefully disable unsupported controls.
        caps.hasOperatingRate = queryCtrl(V4L2_CID_MPEG_VIDC_VIDEO_OPERATING_RATE, nullptr);
        if (isDecoder) {
            caps.hasLowLatencyHint = queryCtrl(V4L2_CID_MPEG_VIDC_VIDEO_LOWLATENCY_HINT, nullptr);
            caps.hasBufferSizeLimit = queryCtrl(V4L2_CID_MPEG_VIDC_VIDEO_BUFFER_SIZE_LIMIT, nullptr);
        } else {
            caps.hasBitrateSavings = queryCtrl(V4L2_CID_MPEG_VIDC_VENC_BITRATE_SAVINGS, nullptr);
            caps.hasVpeCscCustomMatrix = queryCtrl(V4L2_CID_MPEG_VIDC_VIDEO_VPE_CSC_CUSTOM_MATRIX, nullptr);
        }

        // Probe supported profiles & levels (and HEVC tier) for BOTH decoders and encoders.
        // Try standard V4L2 VIDIOC_QUERYMENU first, falling back to v4l2_queryctrl
        // range/bitmask when QUERYMENU is unsupported.
        uint32_t profCid = 0, lvlCid = 0;
        if (type == CodecType::AVC) {
            profCid = V4L2_CID_MPEG_VIDEO_H264_PROFILE;
            lvlCid = V4L2_CID_MPEG_VIDEO_H264_LEVEL;
        } else if (type == CodecType::HEVC || type == CodecType::HEIC) {
            profCid = V4L2_CID_MPEG_VIDEO_HEVC_PROFILE;
            lvlCid = V4L2_CID_MPEG_VIDEO_HEVC_LEVEL;
        } else if (type == CodecType::VP9) {
            profCid = V4L2_CID_MPEG_VIDEO_VP9_PROFILE;
            lvlCid = V4L2_CID_MPEG_VIDC_VIDEO_VP9_LEVEL;
        } else if (type == CodecType::MPEG2) {
            profCid = V4L2_CID_MPEG_VIDC_VIDEO_MPEG2_PROFILE;
            lvlCid = V4L2_CID_MPEG_VIDC_VIDEO_MPEG2_LEVEL;
        } else if (type == CodecType::VP8) {
            // In Codec2, VP8 versions 0..3 map to PROFILE_VP8_0..3 (and LEVEL_UNUSED).
            // msm_vidc reports VP8 versions via V4L2_CID_MPEG_VIDC_VIDEO_VP8_PROFILE_LEVEL
            // (VERSION_0..3), while V4L2_CID_MPEG_VIDEO_VP8_PROFILE only lists PROFILE_0.
            profCid = V4L2_CID_MPEG_VIDC_VIDEO_VP8_PROFILE_LEVEL;
            lvlCid = V4L2_CID_MPEG_VIDC_VIDEO_VP8_PROFILE_LEVEL;
        }

        auto translateProfile = [&](uint32_t cid, int32_t idx, uint32_t* outC2) -> bool {
            if (type == CodecType::VP8 && cid == V4L2_CID_MPEG_VIDC_VIDEO_VP8_PROFILE_LEVEL) {
                switch (idx) {
                    case V4L2_MPEG_VIDC_VIDEO_VP8_VERSION_0: *outC2 = C2Config::PROFILE_VP8_0; return true;
                    case V4L2_MPEG_VIDC_VIDEO_VP8_VERSION_1: *outC2 = C2Config::PROFILE_VP8_1; return true;
                    case V4L2_MPEG_VIDC_VIDEO_VP8_VERSION_2: *outC2 = C2Config::PROFILE_VP8_2; return true;
                    case V4L2_MPEG_VIDC_VIDEO_VP8_VERSION_3: *outC2 = C2Config::PROFILE_VP8_3; return true;
                    default: return false;
                }
            }
            return TranslateV4l2ProfileToC2(type, idx, outC2);
        };

        auto probeProfilesForCid = [&](uint32_t cid) {
            struct v4l2_queryctrl pqc {};
            if (!queryCtrl(cid, &pqc)) return;
            if (pqc.type == V4L2_CTRL_TYPE_MENU && pqc.minimum <= pqc.maximum) {
                const int32_t maxIdx = std::min<int32_t>(pqc.maximum, 63);
                for (int32_t idx = std::max<int32_t>(0, pqc.minimum); idx <= maxIdx; ++idx) {
                    struct v4l2_querymenu qm {};
                    qm.id = cid;
                    qm.index = static_cast<uint32_t>(idx);
                    if (::ioctl(fd, VIDIOC_QUERYMENU, &qm) == 0) {
                        uint32_t c2Prof = 0;
                        if (translateProfile(cid, idx, &c2Prof)) {
                            if (!filterHdrProfiles || !IsHdrProfile(c2Prof)) {
                                PushUnique(&caps.supportedProfiles, c2Prof);
                            }
                        }
                    }
                }
            }
            if (caps.supportedProfiles.empty() && pqc.flags != 0) {
                if (type == CodecType::VP8 && cid == V4L2_CID_MPEG_VIDC_VIDEO_VP8_PROFILE_LEVEL) {
                    for (int32_t bit = V4L2_MPEG_VIDC_VIDEO_VP8_VERSION_0;
                         bit <= V4L2_MPEG_VIDC_VIDEO_VP8_VERSION_3; ++bit) {
                        if ((pqc.flags & (1u << bit)) != 0) {
                            uint32_t c2Prof = 0;
                            if (translateProfile(cid, bit, &c2Prof)) {
                                PushUnique(&caps.supportedProfiles, c2Prof);
                            }
                        }
                    }
                } else {
                    caps.supportedProfiles = V4l2ProfileMaskToC2(type, pqc.flags, filterHdrProfiles);
                }
            }
            if (caps.supportedProfiles.empty() && type == CodecType::VP8 &&
                pqc.minimum >= 0 && pqc.maximum >= pqc.minimum) {
                const int32_t maxIdx = std::min<int32_t>(pqc.maximum, 8);
                for (int32_t idx = pqc.minimum; idx <= maxIdx; ++idx) {
                    uint32_t c2Prof = 0;
                    if (translateProfile(cid, idx, &c2Prof)) {
                        PushUnique(&caps.supportedProfiles, c2Prof);
                    }
                }
            }
        };

        if (profCid) {
            probeProfilesForCid(profCid);
        }
        if (type == CodecType::VP8 && caps.supportedProfiles.empty()) {
            probeProfilesForCid(V4L2_CID_MPEG_VIDEO_VP8_PROFILE);
        }
        if (type == CodecType::VP8 && caps.supportedProfiles.empty()) {
            caps.supportedProfiles.push_back(C2Config::PROFILE_VP8_0);
        }

        bool hevcHighTier = false;
        if (type == CodecType::HEVC || type == CodecType::HEIC) {
            struct v4l2_queryctrl tqc {};
            if (queryCtrl(V4L2_CID_MPEG_VIDEO_HEVC_TIER, &tqc)) {
                struct v4l2_querymenu qm {};
                qm.id = V4L2_CID_MPEG_VIDEO_HEVC_TIER;
                qm.index = V4L2_MPEG_VIDEO_HEVC_TIER_HIGH;
                if (::ioctl(fd, VIDIOC_QUERYMENU, &qm) == 0 ||
                    tqc.maximum >= V4L2_MPEG_VIDEO_HEVC_TIER_HIGH) {
                    hevcHighTier = true;
                }
            }
        }

        if (lvlCid) {
            struct v4l2_queryctrl lqc {};
            if (queryCtrl(lvlCid, &lqc)) {
                if (lqc.type == V4L2_CTRL_TYPE_MENU && lqc.minimum <= lqc.maximum) {
                    const int32_t maxIdx = std::min<int32_t>(lqc.maximum, 63);
                    for (int32_t idx = std::max<int32_t>(0, lqc.minimum); idx <= maxIdx; ++idx) {
                        struct v4l2_querymenu qm {};
                        qm.id = lvlCid;
                        qm.index = static_cast<uint32_t>(idx);
                        if (::ioctl(fd, VIDIOC_QUERYMENU, &qm) == 0) {
                            uint32_t c2Lvl = 0;
                            if (TranslateV4l2LevelToC2(type, idx, /*highTier=*/false, &c2Lvl)) {
                                PushUnique(&caps.supportedLevels, c2Lvl);
                            }
                        }
                    }
                    if ((type == CodecType::HEVC || type == CodecType::HEIC) && hevcHighTier) {
                        for (int32_t idx = std::max<int32_t>(0, lqc.minimum); idx <= maxIdx; ++idx) {
                            struct v4l2_querymenu qm {};
                            qm.id = lvlCid;
                            qm.index = static_cast<uint32_t>(idx);
                            if (::ioctl(fd, VIDIOC_QUERYMENU, &qm) == 0) {
                                uint32_t c2Lvl = 0;
                                if (TranslateV4l2LevelToC2(type, idx, /*highTier=*/true, &c2Lvl)) {
                                    PushUnique(&caps.supportedLevels, c2Lvl);
                                }
                            }
                        }
                    }
                }
                if (caps.supportedLevels.empty()) {
                    caps.supportedLevels = V4l2LevelRangeToC2(type, lqc.maximum, hevcHighTier);
                }
            }
        }

        if (!isDecoder) {
            int32_t lo = 0, hi = 0;
            if (queryRange(V4L2_CID_MPEG_VIDEO_BITRATE, &lo, &hi) && hi > 0) {
                caps.minBitrate = static_cast<uint32_t>(std::max<int32_t>(1, lo));
                caps.maxBitrate = static_cast<uint32_t>(hi);
            }
            if (queryRange(V4L2_CID_MPEG_VIDC_VIDEO_LTRCOUNT, &lo, &hi) && hi >= 0) {
                caps.maxLtrCount = static_cast<uint32_t>(hi);
            }
            if (queryRange(V4L2_CID_MPEG_VIDEO_B_FRAMES, &lo, &hi) && hi >= 0) {
                caps.maxBFrames = static_cast<uint32_t>(hi);
            }
            if (type == CodecType::AVC || type == CodecType::HEVC || type == CodecType::HEIC) {
                // msm_venc packs per-frame-type QP ranges into a single 32-bit control:
                // V4L2_CID_MPEG_VIDEO_HEVC_MIN_QP / MAX_QP uniformly across codecs.
                if (queryRange(V4L2_CID_MPEG_VIDEO_HEVC_MIN_QP, &lo, &hi)) {
                    caps.minQp = std::max<int32_t>(1, lo & 0xFF);
                }
                if (queryRange(V4L2_CID_MPEG_VIDEO_HEVC_MAX_QP, &lo, &hi) && hi > 0) {
                    int32_t q = hi & 0xFF;
                    caps.maxQp = (q > 0 && q <= 51) ? q : 51;
                }
            }
            if (type == CodecType::AVC || type == CodecType::HEVC ||
                type == CodecType::HEIC || type == CodecType::VP8) {
                if (queryRange(V4L2_CID_MPEG_VIDC_VIDEO_HEVC_MAX_HIER_CODING_LAYER, &lo, &hi) && hi >= 0) {
                    caps.maxHierPLayers = static_cast<uint32_t>(hi);
                }
            }
        }

        const bool legacyUbwcCompat =
            isDecoder &&
            ((type == CodecType::MPEG2 && OpenC2PlatformConfig::Get().decMpeg2UbwcOnly()) ||
             (type == CodecType::VP8 && OpenC2PlatformConfig::Get().decVp8LegacyOnly()));
        const bool legacyEncNo10Bit =
            !isDecoder && (type == CodecType::HEVC || type == CodecType::HEIC) && disableEnc10Bit;
        if (legacyUbwcCompat) {
            ALOGI("Probed %s (%s%s codec=%s): %ux%u..%ux%u profs=%zu lvls=%zu (highTier=%d) "
                  "[compat: legacy firmware PRIMARY NV12_UBWC + C2D readback]",
                  devPath, isDecoder ? "dec" : "enc", isSecure ? "/sec" : "",
                  V4l2Device::V4l2PixFmtName(fourcc),
                  caps.minWidth, caps.minHeight, caps.maxWidth, caps.maxHeight,
                  caps.supportedProfiles.size(), caps.supportedLevels.size(), hevcHighTier ? 1 : 0);
        } else if (legacyEncNo10Bit) {
            ALOGI("Probed %s (%s%s codec=%s): %ux%u..%ux%u profs=%zu lvls=%zu (highTier=%d) "
                  "[compat: 10-bit HEVC encoder disabled via vidc_enc_disable_10bit_hevc]",
                  devPath, isDecoder ? "dec" : "enc", isSecure ? "/sec" : "",
                  V4l2Device::V4l2PixFmtName(fourcc),
                  caps.minWidth, caps.minHeight, caps.maxWidth, caps.maxHeight,
                  caps.supportedProfiles.size(), caps.supportedLevels.size(), hevcHighTier ? 1 : 0);
        } else {
            ALOGD("Probed %s (%s%s codec=%s): %ux%u..%ux%u profs=%zu lvls=%zu (highTier=%d)",
                  devPath, isDecoder ? "dec" : "enc", isSecure ? "/sec" : "",
                  V4l2Device::V4l2PixFmtName(fourcc),
                  caps.minWidth, caps.minHeight, caps.maxWidth, caps.maxHeight,
                  caps.supportedProfiles.size(), caps.supportedLevels.size(), hevcHighTier ? 1 : 0);
        }
        ::close(fd);
    } else {
        ALOGD("Device %s unavailable (codec=%s, errno=%d); using fallback caps",
              devPath, V4l2Device::V4l2PixFmtName(fourcc), errno);
    }

    // Fallback bounds only when /dev/video* is unavailable (e.g. host unit tests) or a query omits them.
    if (caps.minWidth == 0) caps.minWidth = 96;
    if (caps.maxWidth == 0) caps.maxWidth = 4096;
    if (caps.stepWidth == 0) caps.stepWidth = 2;
    if (caps.minHeight == 0) caps.minHeight = 96;
    if (caps.maxHeight == 0) caps.maxHeight = 4096;
    if (caps.stepHeight == 0) caps.stepHeight = 2;
    if (!isDecoder) {
        if (caps.minBitrate == 0) caps.minBitrate = 1;
        if (caps.maxBitrate == 0) caps.maxBitrate = 220000000;
        if (caps.minQp == 0) caps.minQp = 1;
        if (caps.maxQp == 0) caps.maxQp = 51;
    }
    {
        std::lock_guard<std::mutex> lk(sCacheLock);
        sCache[key] = caps;
    }
    return caps;
}

}  // namespace openc2
