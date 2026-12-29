/*
 * Copyright (C) 2026 Aman <duckyduckg65@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND.
 * See LICENSE for the full license text.
 */

#pragma once

// Translate color aspects and HDR metadata between Codec2, gralloc and V4L2.

#include <C2Config.h>
#ifndef OPENC2_MAINLINE
#include <color_metadata.h>
#endif
#include <cutils/native_handle.h>
#include <linux/videodev2.h>

#include <cstdint>
#include <vector>

#include "OpenC2Registry.h"

namespace openc2 {

// ISO/IEC 23001-8 (ITU-T H.273) CICP codepoints used by V4L2 Venus VUI/extradata.
namespace IsoColor {
enum Primaries : int32_t {
    PRIMARIES_RESERVED     = 0,
    PRIMARIES_BT709        = 1,
    PRIMARIES_UNSPECIFIED  = 2,
    PRIMARIES_BT470_M      = 4,
    PRIMARIES_BT601_625    = 5,
    PRIMARIES_BT601_525    = 6,
    PRIMARIES_SMPTE_240M   = 7,
    PRIMARIES_GENERIC_FILM = 8,
    PRIMARIES_BT2020       = 9,
};

enum Transfer : int32_t {
    TRANSFER_RESERVED      = 0,
    TRANSFER_BT709         = 1,
    TRANSFER_UNSPECIFIED   = 2,
    TRANSFER_GAMMA22       = 4,
    TRANSFER_GAMMA28       = 5,
    TRANSFER_SMPTE_170M    = 6,
    TRANSFER_SMPTE_240M    = 7,
    TRANSFER_LINEAR        = 8,
    TRANSFER_SRGB          = 13,
    TRANSFER_BT2020_10BIT  = 14,
    TRANSFER_BT2020_12BIT  = 15,
    TRANSFER_ST2084        = 16,
    TRANSFER_HLG           = 18,
};

enum Matrix : int32_t {
    MATRIX_IDENTITY        = 0,
    MATRIX_BT709           = 1,
    MATRIX_UNSPECIFIED     = 2,
    MATRIX_FCC47_73_682    = 4,
    MATRIX_BT470_625       = 5,
    MATRIX_BT601_525       = 6,
    MATRIX_SMPTE_240M      = 7,
    MATRIX_BT2020          = 9,
    MATRIX_BT2020_CONSTANT = 10,
};
}  // namespace IsoColor

struct V4l2Colorimetry {
    uint32_t colorspace = V4L2_COLORSPACE_DEFAULT;
    uint8_t ycbcrEnc = V4L2_YCBCR_ENC_DEFAULT;
    uint8_t quantization = V4L2_QUANTIZATION_DEFAULT;
    uint8_t xferFunc = V4L2_XFER_FUNC_DEFAULT;
};

// Bidirectional color aspects / HDR10 / HDR10+ / dataspace / libqdMetaData helpers.
class OpenC2ColorUtils {
public:
    // Fill default color aspects when stream VUI leaves them unspecified.
    static C2ColorAspectsStruct ResolveColorAspects(
            const C2ColorAspectsStruct& coded,
            const C2ColorAspectsStruct& def,
            uint32_t width, uint32_t height,
            CodecType codecType);

    // Merge incoming bitstream HDR10 static metadata with existing/container metadata
    // field-by-field, preserving non-zero values (VP9 prefers container metadata).
    static C2HdrStaticMetadataStruct ResolveHdrStaticInfo(
            const C2HdrStaticMetadataStruct& coded,
            const C2HdrStaticMetadataStruct& current,
            CodecType codecType);
    static bool HasHdrStaticInfo(const C2HdrStaticMetadataStruct& hdr);
    static bool HdrStaticInfoEqual(const C2HdrStaticMetadataStruct& a,
                                   const C2HdrStaticMetadataStruct& b);

    // Compute Android HAL dataspace (HAL_DATASPACE_*) from C2ColorAspectsStruct.
    static uint32_t ColorAspectsToDataSpace(const C2ColorAspectsStruct& ca);

    // Standard V4L2 colorimetry (mainline Venus v4l2_pix_format_mplane fields).
    static V4l2Colorimetry ToV4l2Colorimetry(const C2ColorAspectsStruct& ca);
    static C2ColorAspectsStruct FromV4l2Colorimetry(const V4l2Colorimetry& vc);

#ifndef OPENC2_MAINLINE
    // Convert between C2ColorAspectsStruct / C2HdrStaticMetadataStruct and Qualcomm ColorMetaData.
    static void ToQdColorMetaData(const C2ColorAspectsStruct& ca,
                                  const C2HdrStaticMetadataStruct* hdrStatic,
                                  const std::vector<uint8_t>* hdr10Plus,
                                  ColorMetaData* out);

    static void FromQdColorMetaData(const ColorMetaData& meta,
                                    C2ColorAspectsStruct* outCa,
                                    bool* outHasHdr,
                                    C2HdrStaticMetadataStruct* outHdr);

    static bool ReadEncoderGrallocColorMetadata(native_handle_t* importedHandle,
                                                ColorMetaData* outMeta);
#endif

    // Write COLOR_METADATA, PP_PARAM_INTERLACED, optional UPDATE_REFRESH_RATE & VIDEO_TIMESTAMP_INFO.
    static void WriteDecoderGrallocMetadata(native_handle_t* importedHandle,
                                            const C2ColorAspectsStruct& ca,
                                            const C2HdrStaticMetadataStruct* hdrStatic,
                                            const std::vector<uint8_t>* hdr10Plus,
                                            bool isInterlaced,
                                            float refreshRateHz = 0.0f,
                                            int64_t timestampUs = -1,
                                            uint32_t frameNumber = 0);

    // Read GET_VT_TIMESTAMP, GET_CVP_METADATA & GET_UBWC_CR_STATS_INFO.
    static bool ReadEncoderGrallocVtTimestampUs(native_handle_t* importedHandle,
                                                int64_t* outTsUs);
    static bool ReadEncoderGrallocCvpMetadata(native_handle_t* importedHandle,
                                              std::vector<uint8_t>* outPayload,
                                              uint32_t* outCaptureFpsQ16 = nullptr,
                                              uint32_t* outCvpFpsQ16 = nullptr);
    static bool ReadEncoderGrallocUbwcStats(native_handle_t* importedHandle,
                                            uint32_t* outValidCount);
    static float QueryMaxDisplayRefreshRateHz();

    // ISO/IEC 23001-8 (ITU-T H.273) CICP conversions for V4L2 Venus controls & extradata.
    static int32_t C2PrimariesToIso(C2Color::primaries_t p);
    static int32_t C2TransferToIso(C2Color::transfer_t t);
    static int32_t C2MatrixToIso(C2Color::matrix_t m);
    static C2Color::primaries_t IsoPrimariesToC2(uint32_t iso);
    static C2Color::transfer_t IsoTransferToC2(uint32_t iso);
    static C2Color::matrix_t IsoMatrixToC2(uint32_t iso);
};

}  // namespace openc2
