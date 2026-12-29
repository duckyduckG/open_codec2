/*
 * Copyright (C) 2026 Aman <duckyduckg65@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND.
 * See LICENSE for the full license text.
 */

#pragma once

// Build the codec registry from probed V4L2 hardware capabilities.

#include <C2Component.h>

#include <cstdint>
#include <string>
#include <vector>

namespace openc2 {

enum class CodecType : uint32_t {
    AVC = 0,
    HEVC,
    MPEG2,
    VP8,
    VP9,
    HEIC,
};

struct CodecDescriptor {
    std::string c2Name;
    std::string mediaType;
    std::string alias;
    C2Component::kind_t kind = C2Component::KIND_OTHER;
    C2Component::domain_t domain = C2Component::DOMAIN_VIDEO;
    CodecType codecType = CodecType::AVC;
    bool isSecure = false;
    bool isLowLatency = false;
    bool isCqMode = false;
    uint32_t rank = 0x100;
    uint32_t minWidth = 96;
    uint32_t minHeight = 96;
    uint32_t maxWidth = 4096;
    uint32_t maxHeight = 4096;
    uint32_t maxBitrate = 220000000;
    uint32_t maxFrameRate = 480;
    uint32_t maxInstances = 16;
};

// Dynamically probed from live V4L2 hardware capabilities + OpenC2Platform.
const std::vector<CodecDescriptor>& GetCodecDescriptors();
// Re-probe hardware capabilities directly (useful for unit tests with mock V4L2).
std::vector<CodecDescriptor> ProbeCodecDescriptors();
const CodecDescriptor* FindCodecDescriptor(const std::string& c2Name);

}  // namespace openc2
