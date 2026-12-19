/*
 * Copyright (C) 2026 Aman <duckyduckg65@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND.
 * See LICENSE for the full license text.
 */

#pragma once

// Read codec policy and feature switches from the vendor system properties XML.

#include <C2Component.h>
#include <cstdint>
#include <string>
#include <unordered_map>

#include "OpenC2Debug.h"

namespace openc2 {

// Default conceal colors: (Cr << 20) | (Cb << 10) | Y in limited-range 10-bit packing.
inline constexpr int32_t DEFAULT_VIDEO_CONCEAL_COLOR_BLACK       = 0x08020010;  /* (0x80<<20)|(0x80<<10)|0x10 */
inline constexpr int32_t DEFAULT_VIDEO_CONCEAL_COLOR_BLACK_10BIT = 0x20080040;  /* (0x200<<20)|(0x200<<10)|0x40 */

class OpenC2VendorXML {
public:
    static const OpenC2VendorXML& Get();

    int32_t getInt32(const char* key, int32_t defaultVal) const;
    bool getBool(const char* key, bool defaultVal) const;

    // Convenience accessors matching platform system_properties.xml
    int32_t encLinearColorFormat() const { return getInt32("vidc_enc_linear_color_format", 0); }
    bool encInputUbwcUsage() const { return getBool("vidc_enc_input_ubwc_usage", true); }
    int32_t encBitrateSavings() const { return getInt32("vidc_enc_bitrate_savings_enable", 1); }
    bool encCscCustomMatrix() const { return getBool("vidc_enc_csc_custom_matrix", false); }
    int32_t decArbModeOverride() const { return getInt32("vidc_dec_arb_mode_override", 7); }
    int32_t decConcealColor8Bit() const {
        return getInt32("vidc_dec_conceal_color_8bit", DEFAULT_VIDEO_CONCEAL_COLOR_BLACK /* 0x08020010 */);
    }
    int32_t decConcealColor10Bit() const {
        return getInt32("vidc_dec_conceal_color_10bit", DEFAULT_VIDEO_CONCEAL_COLOR_BLACK_10BIT /* 0x20080040 */);
    }
    // Bitmask: bit 0 (0x1) disables decoder HDR, bit 1 (0x2) disables encoder HDR.
    int32_t disableHdrMask() const { return getInt32("vidc_disable_hdr", 0); }
    bool disableHdr(C2Component::kind_t kind) const {
        const int32_t mask = disableHdrMask();
        if (kind == C2Component::KIND_DECODER) return (mask & 0x1) != 0;
        if (kind == C2Component::KIND_ENCODER) return (mask & 0x2) != 0;
        return false;
    }
    // Legacy firmware compatibility flags (e.g. IRIS1 / older Venus firmware)
    bool decMpeg2UbwcOnly() const { return getBool("vidc_dec_mpeg2_ubwc_only", false); }
    bool decVp8LegacyOnly() const { return getBool("vidc_dec_vp8_legacy_only", false); }
    bool encDisable10BitHevc() const { return getBool("vidc_enc_disable_10bit_hevc", false); }

private:
    OpenC2VendorXML();
    void loadFromFile(const char* path);

    std::unordered_map<std::string, std::string> mProps;
};

}  // namespace openc2
