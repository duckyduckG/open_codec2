/*
 * Copyright (C) 2026 Aman <duckyduckg65@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND.
 * See LICENSE for the full license text.
 */

// Translate color and HDR metadata between Codec2 and vendor representations.

#define LOG_TAG "OpenC2ColorUtils"

#include "OpenC2ColorUtils.h"
#include "OpenC2Debug.h"

#include <dlfcn.h>
#ifndef OPENC2_MAINLINE
#include <gr_priv_handle.h>
#include <qdMetaData.h>
#endif
#include <system/graphics-base-v1.0.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

namespace openc2 {

#ifndef OPENC2_MAINLINE
namespace {

static uint32_t ClampFloatToUint32(float v, float scale, uint32_t maxVal) {
    if (!std::isfinite(v) || v <= 0.0f) {
        return 0u;
    }
    const double scaled = static_cast<double>(v) * static_cast<double>(scale);
    if (scaled >= static_cast<double>(maxVal)) {
        return maxVal;
    }
    return static_cast<uint32_t>(std::llround(scaled));
}

}  // namespace
#endif

C2ColorAspectsStruct OpenC2ColorUtils::ResolveColorAspects(
        const C2ColorAspectsStruct& coded,
        const C2ColorAspectsStruct& def,
        uint32_t width, uint32_t height,
        CodecType codecType) {
    C2ColorAspectsStruct out {};
    // VP8/VP9 prefer container/default aspects over bitstream coded aspects when both exist.
    const bool preferDefault = (codecType == CodecType::VP8 || codecType == CodecType::VP9);
    const auto& pref = preferDefault ? def : coded;
    const auto& fb = preferDefault ? coded : def;
    out.range = (pref.range != C2Color::RANGE_UNSPECIFIED) ? pref.range : fb.range;
    out.primaries = (pref.primaries != C2Color::PRIMARIES_UNSPECIFIED) ? pref.primaries : fb.primaries;
    out.transfer = (pref.transfer != C2Color::TRANSFER_UNSPECIFIED) ? pref.transfer : fb.transfer;
    out.matrix = (pref.matrix != C2Color::MATRIX_UNSPECIFIED) ? pref.matrix : fb.matrix;

    // VP8 defaults to BT.601 limited range.
    if (codecType == CodecType::VP8) {
        if (out.range == C2Color::RANGE_UNSPECIFIED) out.range = C2Color::RANGE_LIMITED;
        if (out.primaries == C2Color::PRIMARIES_UNSPECIFIED) out.primaries = C2Color::PRIMARIES_BT601_525;
        if (out.transfer == C2Color::TRANSFER_UNSPECIFIED) out.transfer = C2Color::TRANSFER_170M;
        if (out.matrix == C2Color::MATRIX_UNSPECIFIED) out.matrix = C2Color::MATRIX_BT601;
        return out;
    }

    // Standard SD/HD/UHD defaults (> 720x576 is HD BT.709, >= 3840 or >= 6.27MP is UHD).
    const bool isHd = (width > 720u || height > 576u);
    if (out.range == C2Color::RANGE_UNSPECIFIED) {
        out.range = C2Color::RANGE_LIMITED;
    }
    if (out.primaries == C2Color::PRIMARIES_UNSPECIFIED) {
        out.primaries = isHd ? C2Color::PRIMARIES_BT709 : C2Color::PRIMARIES_BT601_525;
    }
    if (out.transfer == C2Color::TRANSFER_UNSPECIFIED) {
        out.transfer = C2Color::TRANSFER_170M;
    }
    if (out.matrix == C2Color::MATRIX_UNSPECIFIED) {
        out.matrix = isHd ? C2Color::MATRIX_BT709 : C2Color::MATRIX_BT601;
    }
    return out;
}

C2HdrStaticMetadataStruct OpenC2ColorUtils::ResolveHdrStaticInfo(
        const C2HdrStaticMetadataStruct& coded,
        const C2HdrStaticMetadataStruct& current,
        CodecType codecType) {
    const bool preferCurrent = (codecType == CodecType::VP9);
    const auto& pref = preferCurrent ? current : coded;
    const auto& fallback = preferCurrent ? coded : current;
    auto pick = [](float p, float fb) -> float { return (p != 0.0f) ? p : fb; };

    C2HdrStaticMetadataStruct out {};
    out.mastering.red.x = pick(pref.mastering.red.x, fallback.mastering.red.x);
    out.mastering.red.y = pick(pref.mastering.red.y, fallback.mastering.red.y);
    out.mastering.green.x = pick(pref.mastering.green.x, fallback.mastering.green.x);
    out.mastering.green.y = pick(pref.mastering.green.y, fallback.mastering.green.y);
    out.mastering.blue.x = pick(pref.mastering.blue.x, fallback.mastering.blue.x);
    out.mastering.blue.y = pick(pref.mastering.blue.y, fallback.mastering.blue.y);
    out.mastering.white.x = pick(pref.mastering.white.x, fallback.mastering.white.x);
    out.mastering.white.y = pick(pref.mastering.white.y, fallback.mastering.white.y);
    out.mastering.maxLuminance = pick(pref.mastering.maxLuminance, fallback.mastering.maxLuminance);
    out.mastering.minLuminance = pick(pref.mastering.minLuminance, fallback.mastering.minLuminance);
    out.maxCll = pick(pref.maxCll, fallback.maxCll);
    out.maxFall = pick(pref.maxFall, fallback.maxFall);
    return out;
}

bool OpenC2ColorUtils::HasHdrStaticInfo(const C2HdrStaticMetadataStruct& hdr) {
    const auto& m = hdr.mastering;
    return m.red.x > 0.0f || m.red.y > 0.0f ||
           m.green.x > 0.0f || m.green.y > 0.0f ||
           m.blue.x > 0.0f || m.blue.y > 0.0f ||
           m.white.x > 0.0f || m.white.y > 0.0f ||
           m.maxLuminance > 0.0f || m.minLuminance > 0.0f ||
           hdr.maxCll > 0.0f || hdr.maxFall > 0.0f;
}

bool OpenC2ColorUtils::HdrStaticInfoEqual(const C2HdrStaticMetadataStruct& a,
                                          const C2HdrStaticMetadataStruct& b) {
    return a.mastering.red.x == b.mastering.red.x &&
           a.mastering.red.y == b.mastering.red.y &&
           a.mastering.green.x == b.mastering.green.x &&
           a.mastering.green.y == b.mastering.green.y &&
           a.mastering.blue.x == b.mastering.blue.x &&
           a.mastering.blue.y == b.mastering.blue.y &&
           a.mastering.white.x == b.mastering.white.x &&
           a.mastering.white.y == b.mastering.white.y &&
           a.mastering.maxLuminance == b.mastering.maxLuminance &&
           a.mastering.minLuminance == b.mastering.minLuminance &&
           a.maxCll == b.maxCll &&
           a.maxFall == b.maxFall;
}

uint32_t OpenC2ColorUtils::ColorAspectsToDataSpace(const C2ColorAspectsStruct& ca) {
    uint32_t ds = 0;
    switch (ca.primaries) {
        case C2Color::PRIMARIES_BT709:
            ds |= HAL_DATASPACE_STANDARD_BT709;
            break;
        case C2Color::PRIMARIES_BT601_625:
            ds |= HAL_DATASPACE_STANDARD_BT601_625;
            break;
        case C2Color::PRIMARIES_BT601_525:
            ds |= HAL_DATASPACE_STANDARD_BT601_525;
            break;
        case C2Color::PRIMARIES_BT2020:
            ds |= (ca.matrix == C2Color::MATRIX_BT2020_CONSTANT)
                      ? HAL_DATASPACE_STANDARD_BT2020_CONSTANT_LUMINANCE
                      : HAL_DATASPACE_STANDARD_BT2020;
            break;
        case C2Color::PRIMARIES_BT470_M:
            ds |= HAL_DATASPACE_STANDARD_BT470M;
            break;
        case C2Color::PRIMARIES_GENERIC_FILM:
            ds |= HAL_DATASPACE_STANDARD_FILM;
            break;
        default:
            break;
    }
    switch (ca.transfer) {
        case C2Color::TRANSFER_LINEAR:
            ds |= HAL_DATASPACE_TRANSFER_LINEAR;
            break;
        case C2Color::TRANSFER_SRGB:
            ds |= HAL_DATASPACE_TRANSFER_SRGB;
            break;
        case C2Color::TRANSFER_170M:
            ds |= HAL_DATASPACE_TRANSFER_SMPTE_170M;
            break;
        case C2Color::TRANSFER_GAMMA22:
            ds |= HAL_DATASPACE_TRANSFER_GAMMA2_2;
            break;
        case C2Color::TRANSFER_GAMMA28:
            ds |= HAL_DATASPACE_TRANSFER_GAMMA2_8;
            break;
        case C2Color::TRANSFER_ST2084:
            ds |= HAL_DATASPACE_TRANSFER_ST2084;
            break;
        case C2Color::TRANSFER_HLG:
            ds |= HAL_DATASPACE_TRANSFER_HLG;
            break;
        default:
            break;
    }
    switch (ca.range) {
        case C2Color::RANGE_FULL:
            ds |= HAL_DATASPACE_RANGE_FULL;
            break;
        case C2Color::RANGE_LIMITED:
            ds |= HAL_DATASPACE_RANGE_LIMITED;
            break;
        default:
            break;
    }
    return ds;
}

V4l2Colorimetry OpenC2ColorUtils::ToV4l2Colorimetry(const C2ColorAspectsStruct& ca) {
    V4l2Colorimetry vc{};
    switch (ca.primaries) {
        case C2Color::PRIMARIES_BT709:
            vc.colorspace = V4L2_COLORSPACE_REC709;
            break;
        case C2Color::PRIMARIES_BT470_M:
            vc.colorspace = V4L2_COLORSPACE_470_SYSTEM_M;
            break;
        case C2Color::PRIMARIES_BT601_625:
            vc.colorspace = V4L2_COLORSPACE_470_SYSTEM_BG;
            break;
        case C2Color::PRIMARIES_BT601_525:
            vc.colorspace = V4L2_COLORSPACE_SMPTE170M;
            break;
        case C2Color::PRIMARIES_BT2020:
            vc.colorspace = V4L2_COLORSPACE_BT2020;
            break;
        default:
            vc.colorspace = V4L2_COLORSPACE_DEFAULT;
            break;
    }
    switch (ca.matrix) {
        case C2Color::MATRIX_BT709:
            vc.ycbcrEnc = V4L2_YCBCR_ENC_709;
            break;
        case C2Color::MATRIX_BT601:
            vc.ycbcrEnc = V4L2_YCBCR_ENC_601;
            break;
        case C2Color::MATRIX_240M:
            vc.ycbcrEnc = V4L2_YCBCR_ENC_SMPTE240M;
            break;
        case C2Color::MATRIX_BT2020:
            vc.ycbcrEnc = V4L2_YCBCR_ENC_BT2020;
            break;
        case C2Color::MATRIX_BT2020_CONSTANT:
            vc.ycbcrEnc = V4L2_YCBCR_ENC_BT2020_CONST_LUM;
            break;
        default:
            vc.ycbcrEnc = V4L2_YCBCR_ENC_DEFAULT;
            break;
    }
    switch (ca.transfer) {
        case C2Color::TRANSFER_LINEAR:
            vc.xferFunc = V4L2_XFER_FUNC_NONE;
            break;
        case C2Color::TRANSFER_SRGB:
            vc.xferFunc = V4L2_XFER_FUNC_SRGB;
            break;
        case C2Color::TRANSFER_170M:
        case C2Color::TRANSFER_240M:
            vc.xferFunc = (ca.transfer == C2Color::TRANSFER_240M)
                              ? V4L2_XFER_FUNC_SMPTE240M
                              : V4L2_XFER_FUNC_709;
            break;
        case C2Color::TRANSFER_ST2084:
            vc.xferFunc = V4L2_XFER_FUNC_SMPTE2084;
            break;
        default:
            vc.xferFunc = V4L2_XFER_FUNC_DEFAULT;
            break;
    }
    switch (ca.range) {
        case C2Color::RANGE_FULL:
            vc.quantization = V4L2_QUANTIZATION_FULL_RANGE;
            break;
        case C2Color::RANGE_LIMITED:
            vc.quantization = V4L2_QUANTIZATION_LIM_RANGE;
            break;
        default:
            vc.quantization = V4L2_QUANTIZATION_DEFAULT;
            break;
    }
    return vc;
}

C2ColorAspectsStruct OpenC2ColorUtils::FromV4l2Colorimetry(const V4l2Colorimetry& vc) {
    C2ColorAspectsStruct ca{};
    switch (vc.colorspace) {
        case V4L2_COLORSPACE_REC709:
            ca.primaries = C2Color::PRIMARIES_BT709;
            break;
        case V4L2_COLORSPACE_470_SYSTEM_M:
            ca.primaries = C2Color::PRIMARIES_BT470_M;
            break;
        case V4L2_COLORSPACE_470_SYSTEM_BG:
            ca.primaries = C2Color::PRIMARIES_BT601_625;
            break;
        case V4L2_COLORSPACE_SMPTE170M:
            ca.primaries = C2Color::PRIMARIES_BT601_525;
            break;
        case V4L2_COLORSPACE_BT2020:
            ca.primaries = C2Color::PRIMARIES_BT2020;
            break;
        default:
            ca.primaries = C2Color::PRIMARIES_UNSPECIFIED;
            break;
    }
    switch (vc.ycbcrEnc) {
        case V4L2_YCBCR_ENC_709:
            ca.matrix = C2Color::MATRIX_BT709;
            break;
        case V4L2_YCBCR_ENC_601:
        case V4L2_YCBCR_ENC_XV601:
            ca.matrix = C2Color::MATRIX_BT601;
            break;
        case V4L2_YCBCR_ENC_SMPTE240M:
            ca.matrix = C2Color::MATRIX_240M;
            break;
        case V4L2_YCBCR_ENC_BT2020:
            ca.matrix = C2Color::MATRIX_BT2020;
            break;
        case V4L2_YCBCR_ENC_BT2020_CONST_LUM:
            ca.matrix = C2Color::MATRIX_BT2020_CONSTANT;
            break;
        default:
            ca.matrix = C2Color::MATRIX_UNSPECIFIED;
            break;
    }
    switch (vc.xferFunc) {
        case V4L2_XFER_FUNC_NONE:
            ca.transfer = C2Color::TRANSFER_LINEAR;
            break;
        case V4L2_XFER_FUNC_SRGB:
            ca.transfer = C2Color::TRANSFER_SRGB;
            break;
        case V4L2_XFER_FUNC_709:
            ca.transfer = C2Color::TRANSFER_170M;
            break;
        case V4L2_XFER_FUNC_SMPTE240M:
            ca.transfer = C2Color::TRANSFER_240M;
            break;
        case V4L2_XFER_FUNC_SMPTE2084:
            ca.transfer = C2Color::TRANSFER_ST2084;
            break;
        default:
            ca.transfer = C2Color::TRANSFER_UNSPECIFIED;
            break;
    }
    switch (vc.quantization) {
        case V4L2_QUANTIZATION_FULL_RANGE:
            ca.range = C2Color::RANGE_FULL;
            break;
        case V4L2_QUANTIZATION_LIM_RANGE:
            ca.range = C2Color::RANGE_LIMITED;
            break;
        default:
            ca.range = C2Color::RANGE_UNSPECIFIED;
            break;
    }
    return ca;
}

#ifndef OPENC2_MAINLINE
void OpenC2ColorUtils::ToQdColorMetaData(const C2ColorAspectsStruct& ca,
                                        const C2HdrStaticMetadataStruct* hdrStatic,
                                        const std::vector<uint8_t>* hdr10Plus,
                                        ColorMetaData* out) {
    if (!out) return;
    std::memset(out, 0, sizeof(*out));

    out->range = (ca.range == C2Color::RANGE_FULL) ? Range_Full : Range_Limited;

    switch (ca.primaries) {
        case C2Color::PRIMARIES_BT709:
            out->colorPrimaries = ColorPrimaries_BT709_5;
            break;
        case C2Color::PRIMARIES_BT470_M:
            out->colorPrimaries = ColorPrimaries_BT470_6M;
            break;
        case C2Color::PRIMARIES_BT601_625:
            out->colorPrimaries = ColorPrimaries_BT601_6_625;
            break;
        case C2Color::PRIMARIES_BT601_525:
            out->colorPrimaries = ColorPrimaries_BT601_6_525;
            break;
        case C2Color::PRIMARIES_GENERIC_FILM:
            out->colorPrimaries = ColorPrimaries_GenericFilm;
            break;
        case C2Color::PRIMARIES_BT2020:
            out->colorPrimaries = ColorPrimaries_BT2020;
            break;
        default:
            out->colorPrimaries = ColorPrimaries_BT709_5;
            break;
    }

    switch (ca.transfer) {
        case C2Color::TRANSFER_LINEAR:
            out->transfer = Transfer_Linear;
            break;
        case C2Color::TRANSFER_SRGB:
            out->transfer = Transfer_sRGB;
            break;
        case C2Color::TRANSFER_170M:
            if (out->colorPrimaries == ColorPrimaries_BT709_5) {
                out->transfer = Transfer_sRGB;  // BT.709-5 transfer curve
            } else if (out->colorPrimaries == ColorPrimaries_BT2020) {
                out->transfer = Transfer_BT2020_2_1;
            } else {
                out->transfer = Transfer_SMPTE_170M;
            }
            break;
        case C2Color::TRANSFER_GAMMA22:
            out->transfer = Transfer_Gamma2_2;
            break;
        case C2Color::TRANSFER_GAMMA28:
            out->transfer = Transfer_Gamma2_8;
            break;
        case C2Color::TRANSFER_ST2084:
            out->transfer = Transfer_SMPTE_ST2084;
            break;
        case C2Color::TRANSFER_HLG:
            out->transfer = Transfer_HLG;
            break;
        default:
            out->transfer = Transfer_SMPTE_170M;
            break;
    }

    switch (ca.matrix) {
        case C2Color::MATRIX_BT709:
            out->matrixCoefficients = MatrixCoEff_BT709_5;
            break;
        case C2Color::MATRIX_FCC47_73_682:
            out->matrixCoefficients = MatrixCoeff_FCC_73_682;
            break;
        case C2Color::MATRIX_BT601:
            out->matrixCoefficients = (ca.primaries == C2Color::PRIMARIES_BT601_625)
                                          ? MatrixCoEff_BT601_6_625
                                          : MatrixCoEff_BT601_6_525;
            break;
        case C2Color::MATRIX_240M:
            out->matrixCoefficients = MatrixCoEff_SMPTE240M;
            break;
        case C2Color::MATRIX_BT2020:
            out->matrixCoefficients = MatrixCoEff_BT2020;
            break;
        case C2Color::MATRIX_BT2020_CONSTANT:
            out->matrixCoefficients = MatrixCoEff_BT2020Constant;
            break;
        default:
            out->matrixCoefficients = MatrixCoEff_BT709_5;
            break;
    }

    if (hdrStatic) {
        const auto& m = hdrStatic->mastering;
        if (m.maxLuminance > 0.0f) {
            out->masteringDisplayInfo.colorVolumeSEIEnabled = true;
            // SDM ColorMetaData uses R=0, G=1, B=2 order in 1/50000 units
            out->masteringDisplayInfo.primaries.rgbPrimaries[0][0] =
                ClampFloatToUint32(m.red.x, 50000.0f, 50000u);
            out->masteringDisplayInfo.primaries.rgbPrimaries[0][1] =
                ClampFloatToUint32(m.red.y, 50000.0f, 50000u);
            out->masteringDisplayInfo.primaries.rgbPrimaries[1][0] =
                ClampFloatToUint32(m.green.x, 50000.0f, 50000u);
            out->masteringDisplayInfo.primaries.rgbPrimaries[1][1] =
                ClampFloatToUint32(m.green.y, 50000.0f, 50000u);
            out->masteringDisplayInfo.primaries.rgbPrimaries[2][0] =
                ClampFloatToUint32(m.blue.x, 50000.0f, 50000u);
            out->masteringDisplayInfo.primaries.rgbPrimaries[2][1] =
                ClampFloatToUint32(m.blue.y, 50000.0f, 50000u);
            out->masteringDisplayInfo.primaries.whitePoint[0] =
                ClampFloatToUint32(m.white.x, 50000.0f, 50000u);
            out->masteringDisplayInfo.primaries.whitePoint[1] =
                ClampFloatToUint32(m.white.y, 50000.0f, 50000u);
            out->masteringDisplayInfo.maxDisplayLuminance =
                ClampFloatToUint32(m.maxLuminance, 1.0f, 0xFFFFu);
            out->masteringDisplayInfo.minDisplayLuminance =
                ClampFloatToUint32(m.minLuminance, 10000.0f, 0xFFFFu);
        }
        if (hdrStatic->maxCll > 0.0f || hdrStatic->maxFall > 0.0f) {
            out->contentLightLevel.lightLevelSEIEnabled = true;
            out->contentLightLevel.maxContentLightLevel =
                ClampFloatToUint32(hdrStatic->maxCll, 1.0f, 0xFFFFu);
            const uint32_t fall = ClampFloatToUint32(hdrStatic->maxFall, 1.0f, 0xFFFFu);
            // Populate both legacy (minPicAverageLightLevel) and CTA-861-G (maxPicAverageLightLevel)
            // fields for full compatibility across msmnile and newer SDM versions.
            out->contentLightLevel.minPicAverageLightLevel = fall;
            out->contentLightLevel.maxPicAverageLightLevel = fall;
        }
    }

    if (hdr10Plus && !hdr10Plus->empty()) {
        size_t copyLen = std::min<size_t>(hdr10Plus->size(), HDR_DYNAMIC_META_DATA_SZ);
        out->dynamicMetaDataValid = true;
        out->dynamicMetaDataLen = static_cast<uint32_t>(copyLen);
        std::memcpy(out->dynamicMetaDataPayload, hdr10Plus->data(), copyLen);
    }
}

void OpenC2ColorUtils::FromQdColorMetaData(const ColorMetaData& meta,
                                          C2ColorAspectsStruct* outCa,
                                          bool* outHasHdr,
                                          C2HdrStaticMetadataStruct* outHdr) {
    if (outCa) {
        if (meta.range == Range_Full) {
            outCa->range = C2Color::RANGE_FULL;
        } else if (meta.range == Range_Limited) {
            outCa->range = C2Color::RANGE_LIMITED;
        } else {
            outCa->range = C2Color::RANGE_UNSPECIFIED;
        }
        switch (meta.colorPrimaries) {
            case ColorPrimaries_BT709_5:
                outCa->primaries = C2Color::PRIMARIES_BT709;
                break;
            case ColorPrimaries_BT470_6M:
                outCa->primaries = C2Color::PRIMARIES_BT470_M;
                break;
            case ColorPrimaries_BT601_6_625:
                outCa->primaries = C2Color::PRIMARIES_BT601_625;
                break;
            case ColorPrimaries_BT601_6_525:
                outCa->primaries = C2Color::PRIMARIES_BT601_525;
                break;
            case ColorPrimaries_GenericFilm:
                outCa->primaries = C2Color::PRIMARIES_GENERIC_FILM;
                break;
            case ColorPrimaries_BT2020:
                outCa->primaries = C2Color::PRIMARIES_BT2020;
                break;
            default:
                outCa->primaries = C2Color::PRIMARIES_UNSPECIFIED;
                break;
        }
        switch (meta.transfer) {
            case Transfer_Linear:
                outCa->transfer = C2Color::TRANSFER_LINEAR;
                break;
            case Transfer_sRGB:
            case Transfer_sYCC:
                outCa->transfer = C2Color::TRANSFER_SRGB;
                break;
            case Transfer_SMPTE_170M:
            case Transfer_BT2020_2_1:
            case Transfer_BT2020_2_2:
                outCa->transfer = C2Color::TRANSFER_170M;
                break;
            case Transfer_Gamma2_2:
                outCa->transfer = C2Color::TRANSFER_GAMMA22;
                break;
            case Transfer_Gamma2_8:
                outCa->transfer = C2Color::TRANSFER_GAMMA28;
                break;
            case Transfer_SMPTE_ST2084:
                outCa->transfer = C2Color::TRANSFER_ST2084;
                break;
            case Transfer_HLG:
                outCa->transfer = C2Color::TRANSFER_HLG;
                break;
            default:
                outCa->transfer = C2Color::TRANSFER_UNSPECIFIED;
                break;
        }
        switch (meta.matrixCoefficients) {
            case MatrixCoEff_BT709_5:
                outCa->matrix = C2Color::MATRIX_BT709;
                break;
            case MatrixCoeff_FCC_73_682:
                outCa->matrix = C2Color::MATRIX_FCC47_73_682;
                break;
            case MatrixCoEff_BT601_6_625:
            case MatrixCoEff_BT601_6_525:
                outCa->matrix = C2Color::MATRIX_BT601;
                break;
            case MatrixCoEff_SMPTE240M:
                outCa->matrix = C2Color::MATRIX_240M;
                break;
            case MatrixCoEff_BT2020:
                outCa->matrix = C2Color::MATRIX_BT2020;
                break;
            case MatrixCoEff_BT2020Constant:
                outCa->matrix = C2Color::MATRIX_BT2020_CONSTANT;
                break;
            default:
                outCa->matrix = C2Color::MATRIX_UNSPECIFIED;
                break;
        }
    }

    if (outHasHdr) *outHasHdr = false;
    if (outHdr && (meta.masteringDisplayInfo.colorVolumeSEIEnabled ||
                   meta.contentLightLevel.lightLevelSEIEnabled)) {
        std::memset(outHdr, 0, sizeof(*outHdr));
        if (meta.masteringDisplayInfo.colorVolumeSEIEnabled) {
            const auto& p = meta.masteringDisplayInfo.primaries;
            outHdr->mastering.red.x = p.rgbPrimaries[0][0] / 50000.0f;
            outHdr->mastering.red.y = p.rgbPrimaries[0][1] / 50000.0f;
            outHdr->mastering.green.x = p.rgbPrimaries[1][0] / 50000.0f;
            outHdr->mastering.green.y = p.rgbPrimaries[1][1] / 50000.0f;
            outHdr->mastering.blue.x = p.rgbPrimaries[2][0] / 50000.0f;
            outHdr->mastering.blue.y = p.rgbPrimaries[2][1] / 50000.0f;
            outHdr->mastering.white.x = p.whitePoint[0] / 50000.0f;
            outHdr->mastering.white.y = p.whitePoint[1] / 50000.0f;
            outHdr->mastering.maxLuminance = static_cast<float>(meta.masteringDisplayInfo.maxDisplayLuminance);
            outHdr->mastering.minLuminance = meta.masteringDisplayInfo.minDisplayLuminance / 10000.0f;
        }
        if (meta.contentLightLevel.lightLevelSEIEnabled) {
            outHdr->maxCll = static_cast<float>(meta.contentLightLevel.maxContentLightLevel);
            const uint32_t fall = meta.contentLightLevel.maxPicAverageLightLevel
                                      ? meta.contentLightLevel.maxPicAverageLightLevel
                                      : meta.contentLightLevel.minPicAverageLightLevel;
            outHdr->maxFall = static_cast<float>(fall);
        }
        if (outHasHdr) *outHasHdr = true;
    }
}

bool OpenC2ColorUtils::ReadEncoderGrallocColorMetadata(native_handle_t* importedHandle,
                                                       ColorMetaData* outMeta) {
    if (!importedHandle || !outMeta) return false;
    auto* priv = reinterpret_cast<private_handle_t*>(importedHandle);
    std::memset(outMeta, 0, sizeof(*outMeta));
    return ::getMetaData(priv, GET_COLOR_METADATA, outMeta) == 0;
}
#endif  // !OPENC2_MAINLINE

void OpenC2ColorUtils::WriteDecoderGrallocMetadata(native_handle_t* importedHandle,
                                                  const C2ColorAspectsStruct& ca,
                                                  const C2HdrStaticMetadataStruct* hdrStatic,
                                                  const std::vector<uint8_t>* hdr10Plus,
                                                  bool isInterlaced,
                                                  float refreshRateHz,
                                                  int64_t timestampUs,
                                                  uint32_t frameNumber) {
#ifdef OPENC2_MAINLINE
    (void)importedHandle;
    (void)ca;
    (void)hdrStatic;
    (void)hdr10Plus;
    (void)isInterlaced;
    (void)refreshRateHz;
    (void)timestampUs;
    (void)frameNumber;
#else
    (void)frameNumber;
    if (!importedHandle) return;
    auto* priv = reinterpret_cast<private_handle_t*>(importedHandle);

    ColorMetaData colorMeta {};
    ToQdColorMetaData(ca, hdrStatic, hdr10Plus, &colorMeta);
    ::setMetaData(priv, COLOR_METADATA, &colorMeta);

    int32_t interlacedFlag = isInterlaced ? 1 : 0;
    ::setMetaData(priv, PP_PARAM_INTERLACED, &interlacedFlag);

    if (refreshRateHz > 0.0f) {
        ::setMetaData(priv, UPDATE_REFRESH_RATE, &refreshRateHz);
    }
    if (timestampUs >= 0) {
        uint64_t vtNs = static_cast<uint64_t>(timestampUs) * 1000ULL;
        ::setMetaData(priv, SET_VT_TIMESTAMP, &vtNs);
    }
#endif
}

bool OpenC2ColorUtils::ReadEncoderGrallocVtTimestampUs(native_handle_t* importedHandle,
                                                      int64_t* outTsUs) {
#ifdef OPENC2_MAINLINE
    (void)importedHandle;
    (void)outTsUs;
    return false;
#else
    if (!importedHandle || !outTsUs) return false;
    auto* priv = reinterpret_cast<private_handle_t*>(importedHandle);
    uint64_t vtNs = 0;
    if (::getMetaData(priv, GET_VT_TIMESTAMP, &vtNs) == 0 && vtNs > 0) {
        *outTsUs = static_cast<int64_t>(vtNs / 1000ULL);
        return true;
    }
    return false;
#endif
}

bool OpenC2ColorUtils::ReadEncoderGrallocCvpMetadata(native_handle_t* importedHandle,
                                                     std::vector<uint8_t>* outPayload,
                                                     uint32_t* outCaptureFpsQ16,
                                                     uint32_t* outCvpFpsQ16) {
#ifdef OPENC2_MAINLINE
    (void)importedHandle;
    (void)outPayload;
    (void)outCaptureFpsQ16;
    (void)outCvpFpsQ16;
    return false;
#else
    if (!importedHandle) return false;
    auto* priv = reinterpret_cast<private_handle_t*>(importedHandle);
    CVPMetadata cvp {};
    if (::getMetaData(priv, GET_CVP_METADATA, &cvp) != 0 || cvp.size == 0) {
        return false;
    }
    const size_t copyLen = std::min<size_t>(cvp.size, sizeof(cvp.payload));
    if (outPayload) {
        outPayload->assign(cvp.payload, cvp.payload + copyLen);
    }
    if (outCaptureFpsQ16) *outCaptureFpsQ16 = cvp.capture_frame_rate;
    if (outCvpFpsQ16) *outCvpFpsQ16 = cvp.cvp_frame_rate;
    return true;
#endif
}

bool OpenC2ColorUtils::ReadEncoderGrallocUbwcStats(native_handle_t* importedHandle,
                                                   uint32_t* outValidCount) {
#ifdef OPENC2_MAINLINE
    (void)importedHandle;
    (void)outValidCount;
    return false;
#else
    if (!importedHandle) return false;
    auto* priv = reinterpret_cast<private_handle_t*>(importedHandle);
    UBWCStats stats[UBWC_STATS_ARRAY_SIZE] {};
    if (::getMetaData(priv, GET_UBWC_CR_STATS_INFO, stats) != 0) {
        return false;
    }
    uint32_t valid = 0;
    for (int i = 0; i < UBWC_STATS_ARRAY_SIZE; ++i) {
        if (stats[i].bDataValid) ++valid;
    }
    if (outValidCount) *outValidCount = valid;
    return valid > 0;
#endif
}

float OpenC2ColorUtils::QueryMaxDisplayRefreshRateHz() {
    static const float cached = []() -> float {
        void* lib = ::dlopen("libdisplayconfig.qti.so", RTLD_NOW | RTLD_LOCAL);
        if (!lib) return 0.0f;

        // Matches open-source CAF display_config.h (DisplayConfig::ClientInterface / Attributes).
        struct DisplayAttrs {
            uint32_t vsync_period;
            uint32_t x_res;
            uint32_t y_res;
            float x_dpi;
            float y_dpi;
            int32_t panel_type;
            bool is_yuv;
            uint8_t pad[32];
        };
        using CreateFn = int (*)(std::string, void*, void**);
        using DestroyFn = void (*)(void*);
        using GetCountFn = int (*)(void*, int32_t, uint32_t*);
        using GetAttrFn = int (*)(void*, uint32_t, int32_t, DisplayAttrs*);

        auto createFn = reinterpret_cast<CreateFn>(::dlsym(
            lib,
            "_ZN13DisplayConfig15ClientInterface6CreateENSt3__112basic_stringIcNS1_11char_traitsIcEENS1_9allocatorIcEEEEPNS_14ConfigCallbackEPPS0_"));
        auto destroyFn = reinterpret_cast<DestroyFn>(
            ::dlsym(lib, "_ZN13DisplayConfig15ClientInterface7DestroyEPS0_"));
        auto getCountFn = reinterpret_cast<GetCountFn>(
            ::dlsym(lib, "_ZN13DisplayConfig10ClientImpl14GetConfigCountENS_11DisplayTypeEPj"));
        auto getAttrFn = reinterpret_cast<GetAttrFn>(
            ::dlsym(lib, "_ZN13DisplayConfig10ClientImpl20GetDisplayAttributesEjNS_11DisplayTypeEPNS_10AttributesE"));

        float maxHz = 0.0f;
        if (createFn && destroyFn && getCountFn && getAttrFn) {
            void* client = nullptr;
            const int cRc = createFn(std::string("OpenC2"), nullptr, &client);
            OPENC2_DLOG(Caps, "DisplayConfig::Create rc=%d client=%p", cRc, client);
            if (cRc == 0 && client) {
                uint32_t count = 0;
                constexpr int32_t kDisplayPrimary = 1;  // DisplayType::kPrimary (0 = kInvalid)
                const int nRc = getCountFn(client, kDisplayPrimary, &count);
                OPENC2_DLOG(Caps, "DisplayConfig::GetConfigCount rc=%d count=%u", nRc, count);
                if (nRc == 0 && count > 0 && count <= 64u) {
                    for (uint32_t i = 0; i < count; ++i) {
                        DisplayAttrs attrs {};
                        const int aRc = getAttrFn(client, i, kDisplayPrimary, &attrs);
                        OPENC2_DLOG(Caps, "DisplayConfig[%u] rc=%d vsync=%u %ux%u",
                                    i, aRc, attrs.vsync_period, attrs.x_res, attrs.y_res);
                        if (aRc == 0 && attrs.vsync_period > 0) {
                            const float hz = 1e9f / static_cast<float>(attrs.vsync_period);
                            if (hz > maxHz && hz <= 240.0f) maxHz = hz;
                        }
                    }
                }
                destroyFn(client);
            }
        } else {
            OPENC2_DLOG(Caps, "DisplayConfig symbols missing: create=%p destroy=%p count=%p attr=%p",
                        reinterpret_cast<void*>(createFn), reinterpret_cast<void*>(destroyFn),
                        reinterpret_cast<void*>(getCountFn), reinterpret_cast<void*>(getAttrFn));
        }
        ::dlclose(lib);
        return maxHz;
    }();
    return cached;
}

int32_t OpenC2ColorUtils::C2PrimariesToIso(C2Color::primaries_t p) {
    switch (p) {
        case C2Color::PRIMARIES_BT709:
            return IsoColor::PRIMARIES_BT709;
        case C2Color::PRIMARIES_BT470_M:
            return IsoColor::PRIMARIES_BT470_M;
        case C2Color::PRIMARIES_BT601_625:
            return IsoColor::PRIMARIES_BT601_625;
        case C2Color::PRIMARIES_BT601_525:
            return IsoColor::PRIMARIES_BT601_525;
        case C2Color::PRIMARIES_GENERIC_FILM:
            return IsoColor::PRIMARIES_GENERIC_FILM;
        case C2Color::PRIMARIES_BT2020:
            return IsoColor::PRIMARIES_BT2020;
        default:
            return IsoColor::PRIMARIES_UNSPECIFIED;
    }
}

int32_t OpenC2ColorUtils::C2TransferToIso(C2Color::transfer_t t) {
    switch (t) {
        case C2Color::TRANSFER_LINEAR:
            return IsoColor::TRANSFER_LINEAR;
        case C2Color::TRANSFER_SRGB:
            return IsoColor::TRANSFER_SRGB;
        case C2Color::TRANSFER_170M:
            return IsoColor::TRANSFER_SMPTE_170M;
        case C2Color::TRANSFER_GAMMA22:
            return IsoColor::TRANSFER_GAMMA22;
        case C2Color::TRANSFER_GAMMA28:
            return IsoColor::TRANSFER_GAMMA28;
        case C2Color::TRANSFER_ST2084:
            return IsoColor::TRANSFER_ST2084;
        case C2Color::TRANSFER_HLG:
            return IsoColor::TRANSFER_HLG;
        default:
            return IsoColor::TRANSFER_UNSPECIFIED;
    }
}

int32_t OpenC2ColorUtils::C2MatrixToIso(C2Color::matrix_t m) {
    switch (m) {
        case C2Color::MATRIX_BT709:
            return IsoColor::MATRIX_BT709;
        case C2Color::MATRIX_FCC47_73_682:
            return IsoColor::MATRIX_FCC47_73_682;
        case C2Color::MATRIX_BT601:
            return IsoColor::MATRIX_BT601_525;
        case C2Color::MATRIX_240M:
            return IsoColor::MATRIX_SMPTE_240M;
        case C2Color::MATRIX_BT2020:
            return IsoColor::MATRIX_BT2020;
        case C2Color::MATRIX_BT2020_CONSTANT:
            return IsoColor::MATRIX_BT2020_CONSTANT;
        default:
            return IsoColor::MATRIX_UNSPECIFIED;
    }
}

C2Color::primaries_t OpenC2ColorUtils::IsoPrimariesToC2(uint32_t iso) {
    switch (static_cast<int32_t>(iso)) {
        case IsoColor::PRIMARIES_BT709:
            return C2Color::PRIMARIES_BT709;
        case IsoColor::PRIMARIES_BT470_M:
            return C2Color::PRIMARIES_BT470_M;
        case IsoColor::PRIMARIES_BT601_625:
            return C2Color::PRIMARIES_BT601_625;
        case IsoColor::PRIMARIES_BT601_525:
        case IsoColor::PRIMARIES_SMPTE_240M:
            return C2Color::PRIMARIES_BT601_525;
        case IsoColor::PRIMARIES_GENERIC_FILM:
            return C2Color::PRIMARIES_GENERIC_FILM;
        case IsoColor::PRIMARIES_BT2020:
            return C2Color::PRIMARIES_BT2020;
        case IsoColor::PRIMARIES_RESERVED:
        case IsoColor::PRIMARIES_UNSPECIFIED:
            return C2Color::PRIMARIES_UNSPECIFIED;
        default:
            return C2Color::PRIMARIES_OTHER;
    }
}

C2Color::transfer_t OpenC2ColorUtils::IsoTransferToC2(uint32_t iso) {
    switch (static_cast<int32_t>(iso)) {
        case IsoColor::TRANSFER_BT709:
        case IsoColor::TRANSFER_SMPTE_170M:
        case IsoColor::TRANSFER_BT2020_10BIT:
        case IsoColor::TRANSFER_BT2020_12BIT:
            return C2Color::TRANSFER_170M;
        case IsoColor::TRANSFER_GAMMA22:
            return C2Color::TRANSFER_GAMMA22;
        case IsoColor::TRANSFER_GAMMA28:
            return C2Color::TRANSFER_GAMMA28;
        case IsoColor::TRANSFER_SMPTE_240M:
            return C2Color::TRANSFER_240M;
        case IsoColor::TRANSFER_LINEAR:
            return C2Color::TRANSFER_LINEAR;
        case IsoColor::TRANSFER_SRGB:
            return C2Color::TRANSFER_SRGB;
        case IsoColor::TRANSFER_ST2084:
            return C2Color::TRANSFER_ST2084;
        case IsoColor::TRANSFER_HLG:
            return C2Color::TRANSFER_HLG;
        case IsoColor::TRANSFER_RESERVED:
        case IsoColor::TRANSFER_UNSPECIFIED:
            return C2Color::TRANSFER_UNSPECIFIED;
        default:
            return C2Color::TRANSFER_OTHER;
    }
}

C2Color::matrix_t OpenC2ColorUtils::IsoMatrixToC2(uint32_t iso) {
    switch (static_cast<int32_t>(iso)) {
        case IsoColor::MATRIX_BT709:
            return C2Color::MATRIX_BT709;
        case IsoColor::MATRIX_FCC47_73_682:
            return C2Color::MATRIX_FCC47_73_682;
        case IsoColor::MATRIX_BT470_625:
        case IsoColor::MATRIX_BT601_525:
            return C2Color::MATRIX_BT601;
        case IsoColor::MATRIX_SMPTE_240M:
            return C2Color::MATRIX_240M;
        case IsoColor::MATRIX_BT2020:
            return C2Color::MATRIX_BT2020;
        case IsoColor::MATRIX_BT2020_CONSTANT:
            return C2Color::MATRIX_BT2020_CONSTANT;
        case IsoColor::MATRIX_IDENTITY:
        case IsoColor::MATRIX_UNSPECIFIED:
            return C2Color::MATRIX_UNSPECIFIED;
        default:
            return C2Color::MATRIX_OTHER;
    }
}

}  // namespace openc2
