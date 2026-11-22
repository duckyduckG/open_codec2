/*
 * Copyright (C) 2026 Aman <duckyduckg65@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND.
 * See LICENSE for the full license text.
 */

#pragma once

#include <C2Component.h>
#include <C2Config.h>
#include <QtiGrallocDefs.h>
#include <system/graphics-base-v1.0.h>
#include <util/C2InterfaceHelper.h>

#include <functional>
#include <memory>
#include <mutex>
#include <vector>

#include "OpenC2Registry.h"

namespace openc2 {

// Standard HAL / QCOM Venus pixel formats
namespace PixFmt {
static constexpr uint32_t HAL_YCRCB_420_SP    = HAL_PIXEL_FORMAT_YCRCB_420_SP;             /* 0x11 */
static constexpr uint32_t HAL_IMPL_DEFINED    = HAL_PIXEL_FORMAT_IMPLEMENTATION_DEFINED;    /* 0x22 */
static constexpr uint32_t HAL_YCBCR_420_888   = HAL_PIXEL_FORMAT_YCBCR_420_888;             /* 0x23 */
static constexpr uint32_t HAL_NV12_ENCODEABLE = HAL_PIXEL_FORMAT_NV12_ENCODEABLE;           /* 0x102 */
static constexpr uint32_t HAL_NV12_HEIF       = HAL_PIXEL_FORMAT_NV12_HEIF;                 /* 0x116 */
static constexpr uint32_t VENUS_NV12          = HAL_PIXEL_FORMAT_YCbCr_420_SP_VENUS;        /* 0x7FA30C04 */
static constexpr uint32_t VENUS_NV12_UBWC     = HAL_PIXEL_FORMAT_YCbCr_420_SP_VENUS_UBWC;   /* 0x7FA30C06 */
static constexpr uint32_t VENUS_TP10_UBWC     = HAL_PIXEL_FORMAT_YCbCr_420_TP10_UBWC;       /* 0x7FA30C09 */
static constexpr uint32_t VENUS_P010          = HAL_PIXEL_FORMAT_YCbCr_420_P010_VENUS;      /* 0x7FA30C0A */
static constexpr uint32_t VENUS_NV12_HEIF     = 0x7FA30C0Bu;                                /* QCOM legacy NV12 HEIF */
}  // namespace PixFmt

// QTI vendor C2 parameter indices & structs (matching Codec2 structs)
enum QtiVendorParamIndex : C2Param::type_index_t {
    kParamIndexQtiDecThumbnailMode        = C2Param::TYPE_INDEX_VENDOR_START + 0x100,
    kParamIndexQtiDecPictureOrder         = C2Param::TYPE_INDEX_VENDOR_START + 0x101,
    kParamIndexQtiEncSliceSpacing         = C2Param::TYPE_INDEX_VENDOR_START + 0x102,
    kParamIndexQtiEncErrorCorrection      = C2Param::TYPE_INDEX_VENDOR_START + 0x103,
    kParamIndexQtiEncLtrCount             = C2Param::TYPE_INDEX_VENDOR_START + 0x104,
    kParamIndexQtiEncLtr                  = C2Param::TYPE_INDEX_VENDOR_START + 0x105,
    kParamIndexQtiEncCapsLtr              = C2Param::TYPE_INDEX_VENDOR_START + 0x106,
    kParamIndexQtiDecForceNonUbwc         = C2Param::TYPE_INDEX_VENDOR_START + 0x107,
    kParamIndexQtiDecHeifMode             = C2Param::TYPE_INDEX_VENDOR_START + 0x108,
    kParamIndexQtiDecDropCorrupt          = C2Param::TYPE_INDEX_VENDOR_START + 0x109,
    kParamIndexQtiDecTimestampReorder     = C2Param::TYPE_INDEX_VENDOR_START + 0x10A,
    kParamIndexQtiEncBitrateModeExt       = C2Param::TYPE_INDEX_VENDOR_START + 0x10B,
    kParamIndexQtiEncEntropyMode          = C2Param::TYPE_INDEX_VENDOR_START + 0x10C,
    kParamIndexQtiEncInitQp               = C2Param::TYPE_INDEX_VENDOR_START + 0x10D,
    kParamIndexQtiEncCapsVtDriverVersion  = C2Param::TYPE_INDEX_VENDOR_START + 0x10E,
    kParamIndexQtiEncCapsPreproc          = C2Param::TYPE_INDEX_VENDOR_START + 0x10F,
    kParamIndexQtiEncCapsTemporalLayers   = C2Param::TYPE_INDEX_VENDOR_START + 0x110,
    // Lahaina / Kona extended vendor parameters
    kParamIndexQtiEncMirror               = C2Param::TYPE_INDEX_VENDOR_START + 0x111,
    kParamIndexQtiEncCvpMetadata          = C2Param::TYPE_INDEX_VENDOR_START + 0x112,
    kParamIndexQtiEncCvpSkipRatio         = C2Param::TYPE_INDEX_VENDOR_START + 0x113,
    kParamIndexQtiEncUbwcStats            = C2Param::TYPE_INDEX_VENDOR_START + 0x114,
    kParamIndexQtiEncMisrInfo             = C2Param::TYPE_INDEX_VENDOR_START + 0x115,
    kParamIndexQtiEncBlurInfo             = C2Param::TYPE_INDEX_VENDOR_START + 0x116,
    kParamIndexQtiEncSuperFrame           = C2Param::TYPE_INDEX_VENDOR_START + 0x117,
    kParamIndexQtiEncBitrateBoost         = C2Param::TYPE_INDEX_VENDOR_START + 0x118,
    kParamIndexQtiEncNativeRecording      = C2Param::TYPE_INDEX_VENDOR_START + 0x119,
    kParamIndexQtiEncAvTimerTimestamps    = C2Param::TYPE_INDEX_VENDOR_START + 0x11A,
    kParamIndexQtiEncVbvDelay             = C2Param::TYPE_INDEX_VENDOR_START + 0x11B,
    kParamIndexQtiEncBaseLayerPid         = C2Param::TYPE_INDEX_VENDOR_START + 0x11C,
    kParamIndexQtiEncRoiInfo              = C2Param::TYPE_INDEX_VENDOR_START + 0x11D,
    kParamIndexQtiEncChromaQpOffset       = C2Param::TYPE_INDEX_VENDOR_START + 0x11E,
    kParamIndexQtiEncDynamicFrameRate     = C2Param::TYPE_INDEX_VENDOR_START + 0x11F,
    kParamIndexQtiEncFrameQp              = C2Param::TYPE_INDEX_VENDOR_START + 0x120,
    kParamIndexQtiEncVp8RefFrame          = C2Param::TYPE_INDEX_VENDOR_START + 0x121,
    kParamIndexQtiDecFramePackS3d         = C2Param::TYPE_INDEX_VENDOR_START + 0x122,
    kParamIndexQtiDecPanScan              = C2Param::TYPE_INDEX_VENDOR_START + 0x123,
    kParamIndexQtiDecConcealedMb          = C2Param::TYPE_INDEX_VENDOR_START + 0x124,
    kParamIndexQtiDecRecoverySei          = C2Param::TYPE_INDEX_VENDOR_START + 0x125,
    kParamIndexQtiDecDts                  = C2Param::TYPE_INDEX_VENDOR_START + 0x126,
    kParamIndexQtiDecInterlace            = C2Param::TYPE_INDEX_VENDOR_START + 0x127,
    kParamIndexQtiDecScalar               = C2Param::TYPE_INDEX_VENDOR_START + 0x128,
    kParamIndexQtiDecNalLength            = C2Param::TYPE_INDEX_VENDOR_START + 0x129,
    kParamIndexQtiDecDeinterlace          = C2Param::TYPE_INDEX_VENDOR_START + 0x12A,
    kParamIndexQtiDecRenderFrameRate      = C2Param::TYPE_INDEX_VENDOR_START + 0x12B,
    kParamIndexQtiDecVideoRefreshRate     = C2Param::TYPE_INDEX_VENDOR_START + 0x12C,
    kParamIndexQtiDecCapsVtDriverVersion  = C2Param::TYPE_INDEX_VENDOR_START + 0x12D,
};

struct C2QtiDecPictureOrderStruct {
    int32_t enable;
    C2QtiDecPictureOrderStruct(int32_t enable_ = 0) : enable(enable_) {}
    DEFINE_C2STRUCT(QtiDecPictureOrder)
} C2_PACK;

struct C2QtiEncSliceSpacingStruct {
    int32_t spacing;
    C2QtiEncSliceSpacingStruct(int32_t spacing_ = 0) : spacing(spacing_) {}
    DEFINE_C2STRUCT(QtiEncSliceSpacing)
} C2_PACK;

struct C2QtiEncErrorCorrectionStruct {
    int32_t resyncMarkerSpacingBits;
    C2QtiEncErrorCorrectionStruct(int32_t bits_ = 0) : resyncMarkerSpacingBits(bits_) {}
    DEFINE_C2STRUCT(QtiEncErrorCorrection)
} C2_PACK;

struct C2QtiEncLtrCountStruct {
    int32_t numLtrFrames;
    C2QtiEncLtrCountStruct(int32_t count_ = 0) : numLtrFrames(count_) {}
    DEFINE_C2STRUCT(QtiEncLtrCount)
} C2_PACK;

struct C2QtiEncLtrStruct {
    int32_t markFrame;
    int32_t useFrame;
    C2QtiEncLtrStruct(int32_t mark_ = -1, int32_t use_ = -1) : markFrame(mark_), useFrame(use_) {}
    DEFINE_C2STRUCT(QtiEncLtr)
} C2_PACK;

struct C2QtiEncCapsLtrStruct {
    int32_t maxCount;
    C2QtiEncCapsLtrStruct(int32_t max_ = 0) : maxCount(max_) {}
    DEFINE_C2STRUCT(QtiEncCapsLtr)
} C2_PACK;

struct C2QtiEncInitQpStruct {
    int32_t qpI;
    int32_t qpP;
    int32_t qpB;
    int32_t qpIEnable;
    int32_t qpPEnable;
    int32_t qpBEnable;
    C2QtiEncInitQpStruct(int32_t i = 0, int32_t p = 0, int32_t b = 0,
                         int32_t ie = 0, int32_t pe = 0, int32_t be = 0)
        : qpI(i), qpP(p), qpB(b), qpIEnable(ie), qpPEnable(pe), qpBEnable(be) {}
    DEFINE_C2STRUCT(QtiEncInitQp)
} C2_PACK;

struct C2QtiEncCapsVtDriverVersionStruct {
    int32_t number;
    C2QtiEncCapsVtDriverVersionStruct(int32_t num = 65536) : number(num) {}
    DEFINE_C2STRUCT(QtiEncCapsVtDriverVersion)
} C2_PACK;

struct C2QtiEncCapsPreprocStruct {
    int32_t maxDownscaleFactor;
    int32_t rotation;
    C2QtiEncCapsPreprocStruct(int32_t scale = 1, int32_t rot = 1)
        : maxDownscaleFactor(scale), rotation(rot) {}
    DEFINE_C2STRUCT(QtiEncCapsPreproc)
} C2_PACK;

struct C2QtiEncCapsTemporalLayersStruct {
    int32_t maxPCount;
    int32_t maxBCount;
    C2QtiEncCapsTemporalLayersStruct(int32_t p = 0, int32_t b = 0)
        : maxPCount(p), maxBCount(b) {}
    DEFINE_C2STRUCT(QtiEncCapsTemporalLayers)
} C2_PACK;

typedef C2GlobalParam<C2Tuning, C2Int32Value, kParamIndexQtiDecThumbnailMode>
        C2QtiDecThumbnailModeTuning;
typedef C2GlobalParam<C2Tuning, C2QtiDecPictureOrderStruct, kParamIndexQtiDecPictureOrder>
        C2QtiDecPictureOrderTuning;
typedef C2GlobalParam<C2Tuning, C2Int32Value, kParamIndexQtiDecForceNonUbwc>
        C2QtiDecForceNonUbwcTuning;
typedef C2GlobalParam<C2Tuning, C2Int32Value, kParamIndexQtiDecHeifMode>
        C2QtiDecHeifModeTuning;
typedef C2GlobalParam<C2Tuning, C2Int32Value, kParamIndexQtiDecDropCorrupt>
        C2QtiDecDropCorruptTuning;
typedef C2GlobalParam<C2Tuning, C2Int32Value, kParamIndexQtiDecTimestampReorder>
        C2QtiDecTimestampReorderTuning;
typedef C2GlobalParam<C2Tuning, C2QtiEncSliceSpacingStruct, kParamIndexQtiEncSliceSpacing>
        C2QtiEncSliceSpacingTuning;
typedef C2GlobalParam<C2Tuning, C2QtiEncErrorCorrectionStruct, kParamIndexQtiEncErrorCorrection>
        C2QtiEncErrorCorrectionTuning;
typedef C2GlobalParam<C2Tuning, C2QtiEncLtrCountStruct, kParamIndexQtiEncLtrCount>
        C2QtiEncLtrCountTuning;
typedef C2GlobalParam<C2Tuning, C2QtiEncLtrStruct, kParamIndexQtiEncLtr>
        C2QtiEncLtrTuning;
typedef C2GlobalParam<C2Info, C2QtiEncCapsLtrStruct, kParamIndexQtiEncCapsLtr>
        C2QtiEncCapsLtrInfo;
typedef C2GlobalParam<C2Tuning, C2Int32Value, kParamIndexQtiEncBitrateModeExt>
        C2QtiEncBitrateModeExtTuning;
typedef C2GlobalParam<C2Tuning, C2Int32Value, kParamIndexQtiEncEntropyMode>
        C2QtiEncEntropyModeTuning;
typedef C2GlobalParam<C2Tuning, C2QtiEncInitQpStruct, kParamIndexQtiEncInitQp>
        C2QtiEncInitQpTuning;
typedef C2GlobalParam<C2Info, C2QtiEncCapsVtDriverVersionStruct, kParamIndexQtiEncCapsVtDriverVersion>
        C2QtiEncCapsVtDriverVersionInfo;
typedef C2GlobalParam<C2Info, C2QtiEncCapsPreprocStruct, kParamIndexQtiEncCapsPreproc>
        C2QtiEncCapsPreprocInfo;
typedef C2GlobalParam<C2Info, C2QtiEncCapsTemporalLayersStruct, kParamIndexQtiEncCapsTemporalLayers>
        C2QtiEncCapsTemporalLayersInfo;

// Lahaina / Kona extended vendor parameter typedefs
typedef C2GlobalParam<C2Tuning, C2Int32Value, kParamIndexQtiEncMirror> C2QtiEncMirrorTuning;
typedef C2GlobalParam<C2Tuning, C2Int32Value, kParamIndexQtiEncCvpMetadata> C2QtiEncCvpMetadataTuning;
typedef C2GlobalParam<C2Tuning, C2Int32Value, kParamIndexQtiEncCvpSkipRatio> C2QtiEncCvpSkipRatioTuning;
typedef C2GlobalParam<C2Info, C2Int32Value, kParamIndexQtiEncUbwcStats> C2QtiEncUbwcStatsInfo;
typedef C2GlobalParam<C2Info, C2Int32Value, kParamIndexQtiEncMisrInfo> C2QtiEncMisrInfo;
typedef C2GlobalParam<C2Tuning, C2Int32Value, kParamIndexQtiEncBlurInfo> C2QtiEncBlurInfoTuning;
typedef C2GlobalParam<C2Tuning, C2Int32Value, kParamIndexQtiEncSuperFrame> C2QtiEncSuperFrameTuning;
typedef C2GlobalParam<C2Tuning, C2Int32Value, kParamIndexQtiEncBitrateBoost> C2QtiEncBitrateBoostTuning;
typedef C2GlobalParam<C2Tuning, C2Int32Value, kParamIndexQtiEncNativeRecording> C2QtiEncNativeRecordingTuning;
typedef C2GlobalParam<C2Tuning, C2Int32Value, kParamIndexQtiEncAvTimerTimestamps> C2QtiEncAvTimerTimestampsTuning;
typedef C2GlobalParam<C2Tuning, C2Int32Value, kParamIndexQtiEncVbvDelay> C2QtiEncVbvDelayTuning;
typedef C2GlobalParam<C2Tuning, C2Int32Value, kParamIndexQtiEncBaseLayerPid> C2QtiEncBaseLayerPidTuning;
typedef C2GlobalParam<C2Tuning, C2Int32Value, kParamIndexQtiEncRoiInfo> C2QtiEncRoiInfoTuning;
typedef C2GlobalParam<C2Tuning, C2Int32Value, kParamIndexQtiEncChromaQpOffset> C2QtiEncChromaQpOffsetTuning;
typedef C2GlobalParam<C2Tuning, C2FloatValue, kParamIndexQtiEncDynamicFrameRate> C2QtiEncDynamicFrameRateTuning;
typedef C2GlobalParam<C2Info, C2Int32Value, kParamIndexQtiEncFrameQp> C2QtiEncFrameQpInfo;
typedef C2GlobalParam<C2Tuning, C2Int32Value, kParamIndexQtiEncVp8RefFrame> C2QtiEncVp8RefFrameTuning;
typedef C2GlobalParam<C2Info, C2Int32Value, kParamIndexQtiDecFramePackS3d> C2QtiDecFramePackS3dInfo;
typedef C2GlobalParam<C2Info, C2Int32Value, kParamIndexQtiDecPanScan> C2QtiDecPanScanInfo;
typedef C2GlobalParam<C2Info, C2Int32Value, kParamIndexQtiDecConcealedMb> C2QtiDecConcealedMbInfo;
typedef C2GlobalParam<C2Info, C2Int32Value, kParamIndexQtiDecRecoverySei> C2QtiDecRecoverySeiInfo;
typedef C2GlobalParam<C2Info, C2Int64Value, kParamIndexQtiDecDts> C2QtiDecDtsInfo;
typedef C2GlobalParam<C2Info, C2Int32Value, kParamIndexQtiDecInterlace> C2QtiDecInterlaceInfo;
typedef C2GlobalParam<C2Tuning, C2Int32Value, kParamIndexQtiDecScalar> C2QtiDecScalarTuning;
typedef C2GlobalParam<C2Tuning, C2Int32Value, kParamIndexQtiDecNalLength> C2QtiDecNalLengthTuning;
typedef C2GlobalParam<C2Tuning, C2Int32Value, kParamIndexQtiDecDeinterlace> C2QtiDecDeinterlaceTuning;
typedef C2GlobalParam<C2Tuning, C2FloatValue, kParamIndexQtiDecRenderFrameRate> C2QtiDecRenderFrameRateTuning;
typedef C2GlobalParam<C2Tuning, C2FloatValue, kParamIndexQtiDecVideoRefreshRate> C2QtiDecVideoRefreshRateTuning;
typedef C2GlobalParam<C2Info, C2QtiEncCapsVtDriverVersionStruct, kParamIndexQtiDecCapsVtDriverVersion>
        C2QtiDecCapsVtDriverVersionInfo;

class OpenC2Interface : public C2InterfaceHelper {
public:
    OpenC2Interface(const CodecDescriptor& desc,
                   std::shared_ptr<C2ReflectorHelper> reflector);
    ~OpenC2Interface() override = default;

    const CodecDescriptor& desc() const { return mDesc; }

    // Accessors used by OpenC2Decoder / OpenC2Encoder
    uint32_t getWidth() const;
    uint32_t getHeight() const;
    uint32_t getPixelFormat() const;
    uint32_t getBitrate() const;
    uint32_t getBitrateMode() const;
    float getFrameRate() const;
    uint32_t getSyncFramePeriodFrames() const;
    uint32_t getProfile() const;
    uint32_t getLevel() const;
    uint32_t getIntraRefreshMode() const;
    float getIntraRefreshPeriod() const;
    bool getLowLatency() const;
    bool getSyncFrameRequestAndClear();
    C2BlockPool::local_id_t getOutputPoolId() const;
    uint32_t getOutputDelay() const;
    uint32_t getInputMaxBufSize() const;
    uint64_t getInputUsage() const;
    uint64_t getOutputUsage() const;
    uint32_t getQuality() const;
    uint32_t getComplexity() const;
    int32_t getEncMirror() const;
    int32_t getEncNativeRecording() const;
    int32_t getEncBitrateBoost() const;
    int32_t getEncChromaQpOffset() const;
    int32_t getEncBlur() const;
    int32_t getEncSuperFrame() const;
    int32_t getEncCvpMetadata() const;
    int32_t getEncCvpSkipRatio() const;
    int32_t getEncRoiInfo() const;
    float getEncDynamicFrameRate() const;
    float getOperatingRate() const;
    int32_t getPriority() const;
    int32_t getRotation() const;
    uint32_t getBFrames() const;
    uint32_t getTemporalLayerCount() const;
    uint32_t getTemporalBLayerCount() const;
    std::vector<float> getTemporalLayerBitrateRatios() const;
    void getTileLayout(uint32_t* tileW, uint32_t* tileH, uint32_t* cols, uint32_t* rows) const;
    bool getInputCrop(uint32_t* left, uint32_t* top, uint32_t* width, uint32_t* height) const;
    bool getPixelAspectRatio(uint32_t* width, uint32_t* height) const;
    bool getThumbnailMode() const;
    bool getDecodeOrder() const;
    bool getDecForceNonUbwc() const;
    bool getDecHeifMode() const;
    bool getDecDropCorrupt() const;
    bool getDecTimestampReorder() const;
    bool getDecLengthPrefixedNal() const;
    float getDecRenderFrameRate() const;
    bool getDecDeinterlace() const;
    uint32_t getPrependHeaderMode() const;
    int32_t getEncEntropyMode() const;
    bool getEncInitQp(int32_t* qpI, int32_t* qpP, int32_t* qpB,
                      bool* enI, bool* enP, bool* enB) const;
    uint32_t getSliceSpacingMb() const;
    uint32_t getSliceSpacingBytes() const;
    uint32_t getLtrCount() const;
    bool getLtrMarkFrameAndClear(int32_t* outIdx);
    bool getLtrUseFrameAndClear(int32_t* outIdx);
    bool getHdrStaticInput(C2HdrStaticMetadataStruct* out) const;
    bool getHdrStaticOutput(C2HdrStaticMetadataStruct* out) const;
    bool getQpRange(int32_t* minQp, int32_t* maxQp) const;
    bool getQpBounds(int32_t* minI, int32_t* maxI,
                     int32_t* minP, int32_t* maxP,
                     int32_t* minB, int32_t* maxB) const;
    C2ColorAspectsStruct getColorAspects() const;
    C2ColorAspectsStruct getCodedColorAspects() const;
    C2ColorAspectsStruct getDefaultColorAspects() const;

    // Runtime updates pushed from V4L2 Venus (port reconfig, crop, color aspects, HDR, dataspace)
    void updateOutputSize(uint32_t width, uint32_t height);
    void updateOutputCrop(uint32_t left, uint32_t top, uint32_t width, uint32_t height);
    void updateOutputPixelFormat(uint32_t format);
    void updateOutputDelay(uint32_t delay);
    void resetOutputDelay();
    void updateInputMaxBufSize(uint32_t size);
    void updateCodedColorAspects(const C2ColorAspectsStruct& aspects);
    void updateOutputColorAspects(const C2ColorAspectsStruct& aspects);
    void updateOutputDataSpace(uint32_t dataSpace);
    void updateHdrStaticOutput(const C2HdrStaticMetadataStruct& hdr);
    void updateDecInterlace(int32_t interlaceMode);

    // Build C2ComponentInterface wrapper for C2Component::intf()
    class Wrapper;

private:
    void initCommonParams();
    void initDecoderParams();
    void initEncoderParams();

    CodecDescriptor mDesc;

    // Common params
    std::shared_ptr<C2ComponentDomainSetting> mDomain;
    std::shared_ptr<C2ComponentKindSetting> mKind;
    std::shared_ptr<C2ApiFeaturesSetting> mApiFeatures;
    std::shared_ptr<C2PortMediaTypeSetting::input> mInputMediaType;
    std::shared_ptr<C2PortMediaTypeSetting::output> mOutputMediaType;
    std::shared_ptr<C2StreamBufferTypeSetting::input> mInputFormat;
    std::shared_ptr<C2StreamBufferTypeSetting::output> mOutputFormat;
    std::shared_ptr<C2PortActualDelayTuning::input> mActualInputDelay;
    std::shared_ptr<C2PortActualDelayTuning::output> mActualOutputDelay;
    std::shared_ptr<C2ActualPipelineDelayTuning> mPipelineDelay;
    std::shared_ptr<C2PortBlockPoolsTuning::output> mOutputBlockPools;
    std::shared_ptr<C2PortAllocatorsTuning::input> mInputAllocators;
    std::shared_ptr<C2PortAllocatorsTuning::output> mOutputAllocators;
    std::shared_ptr<C2StreamUsageTuning::input> mInputUsage;
    std::shared_ptr<C2StreamUsageTuning::output> mOutputUsage;
    std::shared_ptr<C2SecureModeTuning> mSecureMode;
    std::shared_ptr<C2StreamMaxBufferSizeInfo::input> mInputMaxBufSize;
    std::shared_ptr<C2StreamMaxBufferSizeInfo::output> mOutputMaxBufSize;
    std::shared_ptr<C2StreamProfileLevelInfo::input> mDecProfileLevel;
    std::shared_ptr<C2StreamProfileLevelInfo::output> mEncProfileLevel;

    // Video geometry & pixel format
    std::shared_ptr<C2StreamPictureSizeInfo::output> mDecSize;
    std::shared_ptr<C2StreamPictureSizeInfo::input> mEncSize;
    std::shared_ptr<C2StreamMaxPictureSizeTuning::output> mMaxSize;
    std::shared_ptr<C2StreamCropRectInfo::output> mDecCrop;
    std::shared_ptr<C2StreamPixelFormatInfo::output> mDecPixelFormat;
    std::shared_ptr<C2StreamPixelFormatInfo::input> mEncPixelFormat;
    std::shared_ptr<C2StreamFrameRateInfo::output> mDecFrameRate;
    std::shared_ptr<C2StreamFrameRateInfo::input> mEncFrameRate;
    std::shared_ptr<C2OperatingRateTuning> mOperatingRate;
    std::shared_ptr<C2RealTimePriorityTuning> mPriority;
    std::shared_ptr<C2GlobalLowLatencyModeTuning> mLowLatency;

    // Color aspects
    std::shared_ptr<C2StreamColorAspectsTuning::output> mDefaultColorAspects;
    std::shared_ptr<C2StreamColorAspectsInfo::input> mCodedColorAspects;
    std::shared_ptr<C2StreamColorAspectsInfo::output> mColorAspects;
    std::shared_ptr<C2StreamDataSpaceInfo::input> mInputDataSpace;
    std::shared_ptr<C2StreamDataSpaceInfo::output> mOutputDataSpace;

    // Encoder-specific
    std::shared_ptr<C2StreamBitrateInfo::output> mBitrate;
    std::shared_ptr<C2StreamBitrateModeTuning::output> mBitrateMode;
    std::shared_ptr<C2StreamSyncFrameIntervalTuning::output> mSyncFramePeriod;
    std::shared_ptr<C2StreamRequestSyncFrameTuning::output> mRequestSync;
    std::shared_ptr<C2StreamIntraRefreshTuning::output> mIntraRefresh;
    std::shared_ptr<C2StreamQualityTuning::output> mQuality;
    std::shared_ptr<C2StreamGopTuning::output> mGop;
    std::shared_ptr<C2StreamRotationInfo::input> mRotation;
    std::shared_ptr<C2StreamCropRectInfo::input> mEncCrop;
    std::shared_ptr<C2StreamTemporalLayeringTuning::output> mLayering;
    std::shared_ptr<C2StreamPictureQuantizationTuning::output> mQp;
    std::shared_ptr<C2StreamHdrStaticInfo::output> mDecHdrStatic;
    std::shared_ptr<C2StreamHdrStaticInfo::input> mEncHdrStatic;
    std::shared_ptr<C2StreamHdr10PlusInfo::output> mDecHdr10Plus;
    std::shared_ptr<C2StreamHdr10PlusInfo::input> mEncHdr10Plus;
    std::shared_ptr<C2StreamHdrDynamicMetadataInfo::output> mDecHdrDynamic;
    std::shared_ptr<C2StreamHdrDynamicMetadataInfo::input> mEncHdrDynamic;
    std::shared_ptr<C2StreamPixelAspectRatioInfo::input> mEncPixelAspectRatio;
    std::shared_ptr<C2QtiDecThumbnailModeTuning> mDecThumbnailMode;
    std::shared_ptr<C2QtiDecPictureOrderTuning> mDecPictureOrder;
    std::shared_ptr<C2QtiDecForceNonUbwcTuning> mDecForceNonUbwc;
    std::shared_ptr<C2QtiDecHeifModeTuning> mDecHeifMode;
    std::shared_ptr<C2QtiDecDropCorruptTuning> mDecDropCorrupt;
    std::shared_ptr<C2QtiDecTimestampReorderTuning> mDecTimestampReorder;
    std::shared_ptr<C2PrependHeaderModeSetting> mPrependHeader;
    std::shared_ptr<C2StreamComplexityTuning::output> mComplexity;
    std::shared_ptr<C2StreamTileLayoutInfo::output> mTileLayout;
    std::shared_ptr<C2QtiEncSliceSpacingTuning> mEncSliceSpacing;
    std::shared_ptr<C2QtiEncErrorCorrectionTuning> mEncErrorCorrection;
    std::shared_ptr<C2QtiEncLtrCountTuning> mEncLtrCount;
    std::shared_ptr<C2QtiEncLtrTuning> mEncLtr;
    std::shared_ptr<C2QtiEncCapsLtrInfo> mEncCapsLtr;
    std::shared_ptr<C2QtiEncBitrateModeExtTuning> mEncBitrateModeExt;
    std::shared_ptr<C2QtiEncEntropyModeTuning> mEncEntropyMode;
    std::shared_ptr<C2QtiEncInitQpTuning> mEncInitQp;
    std::shared_ptr<C2QtiEncCapsVtDriverVersionInfo> mEncCapsVtDriverVersion;
    std::shared_ptr<C2QtiEncCapsPreprocInfo> mEncCapsPreproc;
    std::shared_ptr<C2QtiEncCapsTemporalLayersInfo> mEncCapsTemporalLayers;
    // Lahaina / Kona extended vendor parameters
    std::shared_ptr<C2QtiEncMirrorTuning> mEncMirror;
    std::shared_ptr<C2QtiEncCvpMetadataTuning> mEncCvpMetadata;
    std::shared_ptr<C2QtiEncCvpSkipRatioTuning> mEncCvpSkipRatio;
    std::shared_ptr<C2QtiEncUbwcStatsInfo> mEncUbwcStats;
    std::shared_ptr<C2QtiEncMisrInfo> mEncMisrInfo;
    std::shared_ptr<C2QtiEncBlurInfoTuning> mEncBlurInfo;
    std::shared_ptr<C2QtiEncSuperFrameTuning> mEncSuperFrame;
    std::shared_ptr<C2QtiEncBitrateBoostTuning> mEncBitrateBoost;
    std::shared_ptr<C2QtiEncNativeRecordingTuning> mEncNativeRecording;
    std::shared_ptr<C2QtiEncAvTimerTimestampsTuning> mEncAvTimerTimestamps;
    std::shared_ptr<C2QtiEncVbvDelayTuning> mEncVbvDelay;
    std::shared_ptr<C2QtiEncBaseLayerPidTuning> mEncBaseLayerPid;
    std::shared_ptr<C2QtiEncRoiInfoTuning> mEncRoiInfo;
    std::shared_ptr<C2QtiEncChromaQpOffsetTuning> mEncChromaQpOffset;
    std::shared_ptr<C2QtiEncDynamicFrameRateTuning> mEncDynamicFrameRate;
    std::shared_ptr<C2QtiEncFrameQpInfo> mEncFrameQp;
    std::shared_ptr<C2QtiEncVp8RefFrameTuning> mEncVp8RefFrame;
    std::shared_ptr<C2QtiDecFramePackS3dInfo> mDecFramePackS3d;
    std::shared_ptr<C2QtiDecPanScanInfo> mDecPanScan;
    std::shared_ptr<C2QtiDecConcealedMbInfo> mDecConcealedMb;
    std::shared_ptr<C2QtiDecRecoverySeiInfo> mDecRecoverySei;
    std::shared_ptr<C2QtiDecDtsInfo> mDecDts;
    std::shared_ptr<C2QtiDecInterlaceInfo> mDecInterlace;
    std::shared_ptr<C2QtiDecScalarTuning> mDecScalar;
    std::shared_ptr<C2QtiDecNalLengthTuning> mDecNalLength;
    std::shared_ptr<C2QtiDecDeinterlaceTuning> mDecDeinterlace;
    std::shared_ptr<C2QtiDecRenderFrameRateTuning> mDecRenderFrameRate;
    std::shared_ptr<C2QtiDecVideoRefreshRateTuning> mDecVideoRefreshRate;
    std::shared_ptr<C2QtiDecCapsVtDriverVersionInfo> mDecCapsVtDriverVersion;
};

class OpenC2ComponentInterface : public C2ComponentInterface {
public:
    OpenC2ComponentInterface(std::string name,
                            c2_node_id_t id,
                            std::shared_ptr<OpenC2Interface> helper);
    ~OpenC2ComponentInterface() override = default;

    C2String getName() const override { return mName; }
    c2_node_id_t getId() const override { return mId; }

    c2_status_t query_vb(
            const std::vector<C2Param*>& stackParams,
            const std::vector<C2Param::Index>& heapParamIndices,
            c2_blocking_t mayBlock,
            std::vector<std::unique_ptr<C2Param>>* const heapParams) const override;

    c2_status_t config_vb(
            const std::vector<C2Param*>& params,
            c2_blocking_t mayBlock,
            std::vector<std::unique_ptr<C2SettingResult>>* const failures) override;

    c2_status_t createTunnel_sm(c2_node_id_t targetComponent) override;
    c2_status_t releaseTunnel_sm(c2_node_id_t targetComponent) override;

    c2_status_t querySupportedParams_nb(
            std::vector<std::shared_ptr<C2ParamDescriptor>>* const params) const override;

    c2_status_t querySupportedValues_vb(
            std::vector<C2FieldSupportedValuesQuery>& fields,
            c2_blocking_t mayBlock) const override;

    std::shared_ptr<OpenC2Interface> helper() const { return mHelper; }
    void setOnConfigCallback(std::function<void()> cb) {
        std::lock_guard<std::mutex> lk(mConfigCbLock);
        mOnConfigCb = std::move(cb);
    }

private:
    std::string mName;
    c2_node_id_t mId;
    std::shared_ptr<OpenC2Interface> mHelper;
    std::mutex mConfigCbLock;
    std::function<void()> mOnConfigCb;
};

}  // namespace openc2
