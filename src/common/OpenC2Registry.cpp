/*
 * Copyright (C) 2026 Aman <duckyduckg65@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND.
 * See LICENSE for the full license text.
 */

// Build the component list purely from probed V4L2 hardware capabilities.

#define LOG_TAG "OpenC2Registry"

#include "OpenC2Registry.h"

#include <algorithm>
#include <utility>

#include "OpenC2Caps.h"
#include "OpenC2Debug.h"
#include "OpenC2V4l2.h"

namespace openc2 {

namespace {

struct BaseCodecEntry {
    const char* c2Name;
    const char* mediaType;
    const char* alias;
    C2Component::kind_t kind;
    C2Component::domain_t domain;
    CodecType codecType;
    bool isSecure;
    bool isLowLatency;
    bool isCqMode;
};

static constexpr BaseCodecEntry kKnownCodecs[] = {
    {"c2.qti.avc.decoder", "video/avc", "OMX.qcom.video.decoder.avc",
     C2Component::KIND_DECODER, C2Component::DOMAIN_VIDEO, CodecType::AVC, false, false, false},
    {"c2.qti.avc.decoder.low_latency", "video/avc", "",
     C2Component::KIND_DECODER, C2Component::DOMAIN_VIDEO, CodecType::AVC, false, true, false},
    {"c2.qti.avc.decoder.secure", "video/avc", "OMX.qcom.video.decoder.avc.secure",
     C2Component::KIND_DECODER, C2Component::DOMAIN_VIDEO, CodecType::AVC, true, false, false},
    {"c2.qti.hevc.decoder", "video/hevc", "OMX.qcom.video.decoder.hevc",
     C2Component::KIND_DECODER, C2Component::DOMAIN_VIDEO, CodecType::HEVC, false, false, false},
    {"c2.qti.hevc.decoder.low_latency", "video/hevc", "",
     C2Component::KIND_DECODER, C2Component::DOMAIN_VIDEO, CodecType::HEVC, false, true, false},
    {"c2.qti.hevc.decoder.secure", "video/hevc", "OMX.qcom.video.decoder.hevc.secure",
     C2Component::KIND_DECODER, C2Component::DOMAIN_VIDEO, CodecType::HEVC, true, false, false},
    {"c2.qti.vp9.decoder", "video/x-vnd.on2.vp9", "OMX.qcom.video.decoder.vp9",
     C2Component::KIND_DECODER, C2Component::DOMAIN_VIDEO, CodecType::VP9, false, false, false},
    {"c2.qti.vp9.decoder.secure", "video/x-vnd.on2.vp9", "OMX.qcom.video.decoder.vp9.secure",
     C2Component::KIND_DECODER, C2Component::DOMAIN_VIDEO, CodecType::VP9, true, false, false},
    {"c2.qti.vp8.decoder", "video/x-vnd.on2.vp8", "OMX.qcom.video.decoder.vp8",
     C2Component::KIND_DECODER, C2Component::DOMAIN_VIDEO, CodecType::VP8, false, false, false},
    {"c2.qti.mpeg2.decoder", "video/mpeg2", "OMX.qcom.video.decoder.mpeg2",
     C2Component::KIND_DECODER, C2Component::DOMAIN_VIDEO, CodecType::MPEG2, false, false, false},
    {"c2.qti.mpeg2.decoder.secure", "video/mpeg2", "OMX.qcom.video.decoder.mpeg2.secure",
     C2Component::KIND_DECODER, C2Component::DOMAIN_VIDEO, CodecType::MPEG2, true, false, false},
    {"c2.qti.avc.encoder", "video/avc", "OMX.qcom.video.encoder.avc",
     C2Component::KIND_ENCODER, C2Component::DOMAIN_VIDEO, CodecType::AVC, false, false, false},
    {"c2.qti.avc.encoder.secure", "video/avc", "",
     C2Component::KIND_ENCODER, C2Component::DOMAIN_VIDEO, CodecType::AVC, true, false, false},
    {"c2.qti.hevc.encoder", "video/hevc", "OMX.qcom.video.encoder.hevc",
     C2Component::KIND_ENCODER, C2Component::DOMAIN_VIDEO, CodecType::HEVC, false, false, false},
    {"c2.qti.hevc.encoder.secure", "video/hevc", "",
     C2Component::KIND_ENCODER, C2Component::DOMAIN_VIDEO, CodecType::HEVC, true, false, false},
    {"c2.qti.hevc.encoder.cq", "video/hevc", "OMX.qcom.video.encoder.hevc.cq",
     C2Component::KIND_ENCODER, C2Component::DOMAIN_VIDEO, CodecType::HEVC, false, false, true},
    {"c2.qti.heic.encoder", "image/vnd.android.heic", "OMX.qcom.video.encoder.heic",
     C2Component::KIND_ENCODER, C2Component::DOMAIN_IMAGE, CodecType::HEIC, false, false, true},
    {"c2.qti.vp8.encoder", "video/x-vnd.on2.vp8", "OMX.qcom.video.encoder.vp8",
     C2Component::KIND_ENCODER, C2Component::DOMAIN_VIDEO, CodecType::VP8, false, false, false},
};

}  // namespace

std::vector<CodecDescriptor> ProbeCodecDescriptors() {
    const V4l2NodeInfo decNode = V4l2Device::DiscoverNode(true);
    const V4l2NodeInfo encNode = V4l2Device::DiscoverNode(false);
    const bool hasAnyHardwareNode = decNode.valid() || encNode.valid();

    std::vector<CodecDescriptor> res;
    res.reserve(sizeof(kKnownCodecs) / sizeof(kKnownCodecs[0]));

    for (const auto& e : kKnownCodecs) {
        const bool isDecoder = (e.kind == C2Component::KIND_DECODER);
        const V4l2NodeInfo& node = isDecoder ? decNode : encNode;

        // If hardware V4L2 nodes exist on this device, only register codecs
        // supported by the live driver. Mainline qcom-venus does not support
        // secure sessions, low-latency mode, CQ bitrate mode, or HEIC grid encoding.
        if (hasAnyHardwareNode) {
            if (!node.valid()) {
                continue;
            }
            if (node.backend == V4l2BackendKind::MainlineVenus &&
                (e.isSecure || e.isLowLatency || e.isCqMode || e.codecType == CodecType::HEIC)) {
                continue;
            }
        }

        const HardwareCaps caps = ProbeHardwareCaps(e.kind, e.codecType, e.isSecure);
        if (hasAnyHardwareNode && !caps.probed) {
            continue;
        }

        CodecDescriptor d{};
        d.c2Name = e.c2Name;
        d.mediaType = e.mediaType;
        d.alias = e.alias ? e.alias : "";
        d.kind = e.kind;
        d.domain = e.domain;
        d.codecType = e.codecType;
        d.isSecure = e.isSecure;
        d.isLowLatency = e.isLowLatency;
        d.isCqMode = e.isCqMode;
        if (caps.probed) {
            d.minWidth = caps.minWidth;
            d.minHeight = caps.minHeight;
            d.maxWidth = caps.maxWidth;
            d.maxHeight = caps.maxHeight;
        }
        if (caps.maxBitrate > 0) {
            d.maxBitrate = std::min(d.maxBitrate, caps.maxBitrate);
        }
        if (caps.maxFrameRate > 0) {
            d.maxFrameRate = std::min(d.maxFrameRate, caps.maxFrameRate);
        }
        res.push_back(std::move(d));
    }

    OPENC2_INFO("Probed %zu codec descriptors (dec=%s enc=%s)",
                res.size(),
                decNode.valid() ? decNode.path.c_str() : "none",
                encNode.valid() ? encNode.path.c_str() : "none");
    return res;
}

const std::vector<CodecDescriptor>& GetCodecDescriptors() {
    static const std::vector<CodecDescriptor> kCodecs = ProbeCodecDescriptors();
    return kCodecs;
}

const CodecDescriptor* FindCodecDescriptor(const std::string& c2Name) {
    for (const auto& d : GetCodecDescriptors()) {
        if (c2Name == d.c2Name) {
            return &d;
        }
        if (!d.alias.empty() && c2Name == d.alias) {
            return &d;
        }
    }
    return nullptr;
}

}  // namespace openc2
