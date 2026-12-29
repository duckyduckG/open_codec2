/*
 * Copyright (C) 2026 Aman <duckyduckg65@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND.
 * See LICENSE for the full license text.
 */

// Read vendor XML settings that control codec behavior.

#define LOG_TAG "OpenC2VendorXML"

#include "OpenC2VendorXML.h"

#include <cctype>
#include <cstdlib>
#include <fstream>
#include <sstream>

#include "OpenC2Debug.h"

namespace openc2 {

namespace {

static std::string StripXmlComments(const std::string& raw) {
    std::string out;
    out.reserve(raw.size());
    size_t i = 0;
    while (i < raw.size()) {
        if (raw.compare(i, 4, "<!--") == 0) {
            size_t end = raw.find("-->", i + 4);
            if (end == std::string::npos) {
                break;
            }
            i = end + 3;
        } else {
            out.push_back(raw[i++]);
        }
    }
    return out;
}

static std::string ExtractAttr(const std::string& tag, const std::string& key) {
    std::string pat = key + "=";
    size_t pos = 0;
    while ((pos = tag.find(pat, pos)) != std::string::npos) {
        if (pos > 0 && !std::isspace(static_cast<unsigned char>(tag[pos - 1]))) {
            pos += pat.size();
            continue;
        }
        pos += pat.size();
        while (pos < tag.size() && std::isspace(static_cast<unsigned char>(tag[pos]))) ++pos;
        if (pos >= tag.size() || (tag[pos] != '"' && tag[pos] != '\'')) continue;
        char q = tag[pos++];
        size_t end = tag.find(q, pos);
        if (end == std::string::npos) return {};
        return tag.substr(pos, end - pos);
    }
    return {};
}

}  // namespace

const OpenC2VendorXML& OpenC2VendorXML::Get() {
    static OpenC2VendorXML sInstance;
    return sInstance;
}

OpenC2VendorXML::OpenC2VendorXML() {
    if (const char* envPath = std::getenv("OPENC2_PROPS_XML_PATH"); envPath && envPath[0]) {
        loadFromFile(envPath);
        if (!mProps.empty()) {
            OPENC2_INFO("Loaded %zu platform properties from env %s", mProps.size(), envPath);
            return;
        }
    }
    static const char* kVendorPropsPath = "/vendor/etc/system_properties.xml";
    loadFromFile(kVendorPropsPath);
    if (!mProps.empty()) {
        OPENC2_INFO("Loaded %zu platform properties from %s", mProps.size(), kVendorPropsPath);
    }
    if (decMpeg2UbwcOnly() || decVp8LegacyOnly() || !encInputUbwcUsage() || encDisable10BitHevc()) {
        OPENC2_INFO("Legacy VIDC firmware compatibility active: mpeg2_ubwc_only=%d vp8_legacy_only=%d enc_input_ubwc=%d enc_disable_10bit_hevc=%d",
              decMpeg2UbwcOnly() ? 1 : 0, decVp8LegacyOnly() ? 1 : 0,
              encInputUbwcUsage() ? 1 : 0, encDisable10BitHevc() ? 1 : 0);
    }
}

void OpenC2VendorXML::loadFromFile(const char* path) {
    std::ifstream ifs(path);
    if (!ifs.is_open()) return;
    std::ostringstream ss;
    ss << ifs.rdbuf();
    const std::string xml = StripXmlComments(ss.str());

    size_t pos = 0;
    while ((pos = xml.find("<property", pos)) != std::string::npos) {
        size_t end = xml.find('>', pos);
        if (end == std::string::npos) break;
        std::string tag = xml.substr(pos, end - pos + 1);
        pos = end + 1;
        std::string name = ExtractAttr(tag, "name");
        std::string value = ExtractAttr(tag, "value");
        if (!name.empty()) {
            mProps[name] = value;
        }
    }
}

int32_t OpenC2VendorXML::getInt32(const char* key, int32_t defaultVal) const {
    if (!key) return defaultVal;
    auto it = mProps.find(key);
    if (it == mProps.end() || it->second.empty()) return defaultVal;
    char* end = nullptr;
    long v = std::strtol(it->second.c_str(), &end, 0);
    return (end && end != it->second.c_str()) ? static_cast<int32_t>(v) : defaultVal;
}

bool OpenC2VendorXML::getBool(const char* key, bool defaultVal) const {
    if (!key) return defaultVal;
    auto it = mProps.find(key);
    if (it == mProps.end() || it->second.empty()) return defaultVal;
    if (it->second == "true" || it->second == "1") return true;
    if (it->second == "false" || it->second == "0") return false;
    return defaultVal;
}

}  // namespace openc2
