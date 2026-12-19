/*
 * Copyright (C) 2026 Aman <duckyduckg65@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND.
 * See LICENSE for the full license text.
 */

// Build the component list from vendor XML and probed hardware capabilities.

#define LOG_TAG "OpenC2Registry"

#include "OpenC2Registry.h"


#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <sstream>

#include "OpenC2Caps.h"

namespace openc2 {

namespace {

static bool ParseCodecType(const std::string& mediaType, CodecType* out) {
    if (mediaType == "video/avc") {
        *out = CodecType::AVC;
        return true;
    }
    if (mediaType == "video/hevc") {
        *out = CodecType::HEVC;
        return true;
    }
    if (mediaType == "image/vnd.android.heic") {
        *out = CodecType::HEIC;
        return true;
    }
    if (mediaType == "video/mpeg2") {
        *out = CodecType::MPEG2;
        return true;
    }
    if (mediaType == "video/x-vnd.on2.vp8") {
        *out = CodecType::VP8;
        return true;
    }
    if (mediaType == "video/x-vnd.on2.vp9") {
        *out = CodecType::VP9;
        return true;
    }
    return false;
}

static bool EndsWith(const std::string& s, const std::string& suffix) {
    return s.size() >= suffix.size() &&
           s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

static std::string ExtractAttr(const std::string& tag, const std::string& attrName) {
    std::string key = attrName + "=";
    size_t pos = 0;
    while ((pos = tag.find(key, pos)) != std::string::npos) {
        if (pos > 0 && !std::isspace(static_cast<unsigned char>(tag[pos - 1]))) {
            pos += key.size();
            continue;
        }
        pos += key.size();
        while (pos < tag.size() && std::isspace(static_cast<unsigned char>(tag[pos]))) ++pos;
        if (pos >= tag.size() || (tag[pos] != '"' && tag[pos] != '\'')) {
            continue;
        }
        char quote = tag[pos++];
        size_t end = tag.find(quote, pos);
        if (end == std::string::npos) {
            return {};
        }
        return tag.substr(pos, end - pos);
    }
    return {};
}

static bool ParseWxH(const std::string& s, uint32_t* w, uint32_t* h) {
    size_t x = s.find('x');
    if (x == std::string::npos) x = s.find('X');
    if (x == std::string::npos) return false;
    uint32_t pw = static_cast<uint32_t>(std::strtoul(s.substr(0, x).c_str(), nullptr, 10));
    uint32_t ph = static_cast<uint32_t>(std::strtoul(s.substr(x + 1).c_str(), nullptr, 10));
    if (pw == 0 || ph == 0) return false;
    *w = pw;
    *h = ph;
    return true;
}

static bool ParseRangeMax(const std::string& s, uint32_t* outMax) {
    size_t dash = s.find('-');
    const std::string& hi = (dash != std::string::npos) ? s.substr(dash + 1) : s;
    uint32_t val = static_cast<uint32_t>(std::strtoul(hi.c_str(), nullptr, 10));
    if (val == 0) return false;
    *outMax = val;
    return true;
}

static std::string StripXmlComments(const std::string& raw) {
    std::string out;
    out.reserve(raw.size());
    size_t i = 0;
    while (i < raw.size()) {
        if (raw.compare(i, 4, "<!--") == 0) {
            size_t end = raw.find("-->", i + 4);
            if (end == std::string::npos) break;
            i = end + 3;
        } else {
            out.push_back(raw[i++]);
        }
    }
    return out;
}

static bool LoadDescriptorsFromXml(const char* path, std::vector<CodecDescriptor>* out) {
    std::ifstream ifs(path);
    if (!ifs.is_open()) {
        return false;
    }
    std::ostringstream ss;
    ss << ifs.rdbuf();
    std::string xml = StripXmlComments(ss.str());

    bool inDecoders = false;
    bool inEncoders = false;
    bool inCodec = false;
    bool hasSizeLimit = false;
    CodecDescriptor cur {};

    size_t pos = 0;
    while ((pos = xml.find('<', pos)) != std::string::npos) {
        size_t end = xml.find('>', pos + 1);
        if (end == std::string::npos) break;
        std::string tag = xml.substr(pos + 1, end - pos - 1);
        pos = end + 1;

        // Trim leading whitespace
        size_t start = 0;
        while (start < tag.size() && std::isspace(static_cast<unsigned char>(tag[start]))) ++start;
        if (start >= tag.size() || tag[start] == '?' || tag[start] == '!') continue;

        bool isClosing = (tag[start] == '/');
        if (isClosing) ++start;
        size_t nameEnd = start;
        while (nameEnd < tag.size() &&
               !std::isspace(static_cast<unsigned char>(tag[nameEnd])) &&
               tag[nameEnd] != '/') {
            ++nameEnd;
        }
        std::string tagName = tag.substr(start, nameEnd - start);
        bool selfClosing = (!tag.empty() && tag.back() == '/');

        if (tagName == "Decoders") {
            inDecoders = !isClosing;
            continue;
        }
        if (tagName == "Encoders") {
            inEncoders = !isClosing;
            continue;
        }

        if (tagName == "MediaCodec") {
            if (isClosing) {
                if (inCodec) {
                    const auto caps = ProbeHardwareCaps(
                        cur.kind, cur.codecType, cur.isSecure);
                    if (caps.probed) {
                        if (!hasSizeLimit) {
                            cur.minWidth = caps.minWidth;
                            cur.minHeight = caps.minHeight;
                            cur.maxWidth = caps.maxWidth;
                            cur.maxHeight = caps.maxHeight;
                        } else {
                            cur.maxWidth = std::min(cur.maxWidth, caps.maxWidth);
                            cur.maxHeight = std::min(cur.maxHeight, caps.maxHeight);
                            cur.minWidth = std::max(cur.minWidth, caps.minWidth);
                            cur.minHeight = std::max(cur.minHeight, caps.minHeight);
                        }
                    }
                    if (caps.maxBitrate) cur.maxBitrate = std::min(cur.maxBitrate, caps.maxBitrate);
                    if (caps.maxFrameRate) cur.maxFrameRate = std::min(cur.maxFrameRate, caps.maxFrameRate);
                    out->push_back(std::move(cur));
                    inCodec = false;
                }
                continue;
            }
            if (inDecoders == inEncoders) continue;

            std::string name = ExtractAttr(tag, "name");
            std::string type = ExtractAttr(tag, "type");
            if (name.rfind("c2.qti.", 0) != 0) continue;

            CodecType codecType {};
            if (!ParseCodecType(type, &codecType)) continue;

            cur = CodecDescriptor{};
            cur.c2Name = name;
            cur.mediaType = type;
            if (inDecoders) cur.kind = C2Component::KIND_DECODER;
            if (inEncoders) cur.kind = C2Component::KIND_ENCODER;
            cur.domain = (type.rfind("image/", 0) == 0)
                             ? C2Component::DOMAIN_IMAGE
                             : C2Component::DOMAIN_VIDEO;
            cur.codecType = codecType;
            cur.isSecure = EndsWith(name, ".secure");
            cur.isLowLatency = EndsWith(name, ".low_latency");
            cur.isCqMode = EndsWith(name, ".cq") || (codecType == CodecType::HEIC);
            std::string rankStr = ExtractAttr(tag, "rank");
            if (!rankStr.empty()) {
                cur.rank = static_cast<uint32_t>(std::strtoul(rankStr.c_str(), nullptr, 0));
            }
            hasSizeLimit = false;
            inCodec = !selfClosing;
            if (selfClosing) {
                out->push_back(std::move(cur));
            }
            continue;
        }

        if (!inCodec || isClosing) continue;

        if (tagName == "Alias") {
            std::string alias = ExtractAttr(tag, "name");
            if (!alias.empty() && cur.alias.empty()) {
                cur.alias = alias;
            }
        } else if (tagName == "Limit") {
            std::string lname = ExtractAttr(tag, "name");
            if (lname == "size") {
                std::string minS = ExtractAttr(tag, "min");
                std::string maxS = ExtractAttr(tag, "max");
                uint32_t w = 0, h = 0;
                if (ParseWxH(minS, &w, &h)) {
                    cur.minWidth = w;
                    cur.minHeight = h;
                    hasSizeLimit = true;
                }
                if (ParseWxH(maxS, &w, &h)) {
                    cur.maxWidth = w;
                    cur.maxHeight = h;
                    hasSizeLimit = true;
                }
            } else if (lname == "bitrate") {
                std::string range = ExtractAttr(tag, "range");
                std::string maxS = ExtractAttr(tag, "max");
                uint32_t val = 0;
                if (!range.empty() && ParseRangeMax(range, &val)) {
                    cur.maxBitrate = val;
                } else if (!maxS.empty() && ParseRangeMax(maxS, &val)) {
                    cur.maxBitrate = val;
                }
            } else if (lname == "frame-rate") {
                std::string range = ExtractAttr(tag, "range");
                uint32_t val = 0;
                if (!range.empty() && ParseRangeMax(range, &val)) {
                    cur.maxFrameRate = val;
                }
            } else if (lname == "concurrent-instances") {
                std::string maxS = ExtractAttr(tag, "max");
                uint32_t val = 0;
                if (!maxS.empty() && ParseRangeMax(maxS, &val)) {
                    cur.maxInstances = val;
                }
            }
        } else if (tagName == "Feature") {
            std::string fname = ExtractAttr(tag, "name");
            if (fname == "secure-playback") {
                cur.isSecure = true;
            } else if (fname == "low-latency") {
                cur.isLowLatency = true;
            } else if (fname == "bitrate-modes") {
                std::string val = ExtractAttr(tag, "value");
                if (val == "CQ") {
                    cur.isCqMode = true;
                }
            }
        }
    }

    return !out->empty();
}

static std::vector<CodecDescriptor> BuildFallbackDescriptors() {
    struct BaseEntry {
        const char* c2Name;
        const char* mediaType;
        C2Component::kind_t kind;
        C2Component::domain_t domain;
        CodecType codecType;
        bool isSecure;
        bool isLowLatency;
        bool isCqMode;
    };
    static const BaseEntry kMinimal[] = {
        {"c2.qti.avc.decoder", "video/avc",
         C2Component::KIND_DECODER, C2Component::DOMAIN_VIDEO, CodecType::AVC, false, false, false},
        {"c2.qti.avc.decoder.low_latency", "video/avc",
         C2Component::KIND_DECODER, C2Component::DOMAIN_VIDEO, CodecType::AVC, false, true, false},
        {"c2.qti.avc.decoder.secure", "video/avc",
         C2Component::KIND_DECODER, C2Component::DOMAIN_VIDEO, CodecType::AVC, true, false, false},
        {"c2.qti.hevc.decoder", "video/hevc",
         C2Component::KIND_DECODER, C2Component::DOMAIN_VIDEO, CodecType::HEVC, false, false, false},
        {"c2.qti.hevc.decoder.low_latency", "video/hevc",
         C2Component::KIND_DECODER, C2Component::DOMAIN_VIDEO, CodecType::HEVC, false, true, false},
        {"c2.qti.hevc.decoder.secure", "video/hevc",
         C2Component::KIND_DECODER, C2Component::DOMAIN_VIDEO, CodecType::HEVC, true, false, false},
        {"c2.qti.vp9.decoder", "video/x-vnd.on2.vp9",
         C2Component::KIND_DECODER, C2Component::DOMAIN_VIDEO, CodecType::VP9, false, false, false},
        {"c2.qti.vp9.decoder.secure", "video/x-vnd.on2.vp9",
         C2Component::KIND_DECODER, C2Component::DOMAIN_VIDEO, CodecType::VP9, true, false, false},
        {"c2.qti.vp8.decoder", "video/x-vnd.on2.vp8",
         C2Component::KIND_DECODER, C2Component::DOMAIN_VIDEO, CodecType::VP8, false, false, false},
        {"c2.qti.mpeg2.decoder", "video/mpeg2",
         C2Component::KIND_DECODER, C2Component::DOMAIN_VIDEO, CodecType::MPEG2, false, false, false},
        {"c2.qti.mpeg2.decoder.secure", "video/mpeg2",
         C2Component::KIND_DECODER, C2Component::DOMAIN_VIDEO, CodecType::MPEG2, true, false, false},
        {"c2.qti.avc.encoder", "video/avc",
         C2Component::KIND_ENCODER, C2Component::DOMAIN_VIDEO, CodecType::AVC, false, false, false},
        {"c2.qti.avc.encoder.secure", "video/avc",
         C2Component::KIND_ENCODER, C2Component::DOMAIN_VIDEO, CodecType::AVC, true, false, false},
        {"c2.qti.hevc.encoder", "video/hevc",
         C2Component::KIND_ENCODER, C2Component::DOMAIN_VIDEO, CodecType::HEVC, false, false, false},
        {"c2.qti.hevc.encoder.secure", "video/hevc",
         C2Component::KIND_ENCODER, C2Component::DOMAIN_VIDEO, CodecType::HEVC, true, false, false},
        {"c2.qti.hevc.encoder.cq", "video/hevc",
         C2Component::KIND_ENCODER, C2Component::DOMAIN_VIDEO, CodecType::HEVC, false, false, true},
        {"c2.qti.heic.encoder", "image/vnd.android.heic",
         C2Component::KIND_ENCODER, C2Component::DOMAIN_IMAGE, CodecType::HEIC, false, false, true},
        {"c2.qti.vp8.encoder", "video/x-vnd.on2.vp8",
         C2Component::KIND_ENCODER, C2Component::DOMAIN_VIDEO, CodecType::VP8, false, false, false},
    };
    std::vector<CodecDescriptor> res;
    for (const auto& e : kMinimal) {
        CodecDescriptor d {};
        d.c2Name = e.c2Name;
        d.mediaType = e.mediaType;
        d.kind = e.kind;
        d.domain = e.domain;
        d.codecType = e.codecType;
        d.isSecure = e.isSecure;
        d.isLowLatency = e.isLowLatency;
        d.isCqMode = e.isCqMode;
        const auto caps = ProbeHardwareCaps(
            d.kind, d.codecType, d.isSecure);
        if (caps.probed) {
            d.minWidth = caps.minWidth;
            d.minHeight = caps.minHeight;
            d.maxWidth = caps.maxWidth;
            d.maxHeight = caps.maxHeight;
            if (caps.maxBitrate > 0) {
                d.maxBitrate = caps.maxBitrate;
            }
        }
        if (caps.maxBitrate) d.maxBitrate = std::min(d.maxBitrate, caps.maxBitrate);
        if (caps.maxFrameRate) d.maxFrameRate = std::min(d.maxFrameRate, caps.maxFrameRate);
        res.push_back(std::move(d));
    }
    return res;
}

static std::vector<CodecDescriptor> InitCodecDescriptors() {
    std::vector<CodecDescriptor> out;
    if (const char* envPath = std::getenv("OPENC2_CODECS_XML_PATH"); envPath && envPath[0]) {
        if (LoadDescriptorsFromXml(envPath, &out)) {
            OPENC2_INFO("Loaded %zu codec descriptors from env %s", out.size(), envPath);
            return out;
        }
    }
    static const char* kXmlPaths[] = {
        "/vendor/etc/media_codecs_c2.xml",
        "/odm/etc/media_codecs_c2.xml",
        "/etc/media_codecs_c2.xml",
    };
    for (const char* path : kXmlPaths) {
        if (LoadDescriptorsFromXml(path, &out)) {
            OPENC2_INFO("Loaded %zu codec descriptors dynamically from %s", out.size(), path);
            return out;
        }
    }
    OPENC2_WARN("No media_codecs_c2.xml found; probing V4L2 driver caps for fallback codec list");
    return BuildFallbackDescriptors();
}

}  // namespace

const std::vector<CodecDescriptor>& GetCodecDescriptors() {
    static const std::vector<CodecDescriptor> kCodecs = InitCodecDescriptors();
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
