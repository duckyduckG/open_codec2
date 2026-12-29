/*
 * Copyright (C) 2026 Aman <duckyduckg65@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND.
 * See LICENSE for the full license text.
 */

// Register codec parameters and validate configuration changes from clients.

#define LOG_TAG "OpenC2Interface"

#include "OpenC2Interface.h"
#include "OpenC2DelayEstimator.h"

#include <C2PlatformSupport.h>
#ifndef OPENC2_MAINLINE
#include <QtiGrallocDefs.h>
#endif
#include <algorithm>
#include <cmath>
#include <limits>
#include <cstring>

#include "OpenC2C2d.h"
#include "OpenC2Caps.h"
#include "OpenC2Platform.h"
#include "OpenC2VendorXML.h"

namespace openc2 {

// Emit FieldList() once for each vendor parameter declared in OpenC2Interface.h.
#define __C2_GENERATE_GLOBAL_VARS__
DESCRIBE_C2STRUCT(QtiDecPictureOrder, {
    DESCRIBE_C2FIELD(enable, "enable")
})

DESCRIBE_C2STRUCT(QtiEncSliceSpacing, {
    DESCRIBE_C2FIELD(spacing, "spacing")
})

DESCRIBE_C2STRUCT(QtiEncErrorCorrection, {
    DESCRIBE_C2FIELD(resyncMarkerSpacingBits, "resync-marker-spacing-bits")
})

DESCRIBE_C2STRUCT(QtiEncLtrCount, {
    DESCRIBE_C2FIELD(numLtrFrames, "num-ltr-frames")
})

DESCRIBE_C2STRUCT(QtiEncLtr, {
    DESCRIBE_C2FIELD(markFrame, "mark-frame")
    DESCRIBE_C2FIELD(useFrame, "use-frame")
})

DESCRIBE_C2STRUCT(QtiEncCapsLtr, {
    DESCRIBE_C2FIELD(maxCount, "max-count")
})

DESCRIBE_C2STRUCT(QtiEncInitQp, {
    DESCRIBE_C2FIELD(qpI, "qp-i")
    DESCRIBE_C2FIELD(qpP, "qp-p")
    DESCRIBE_C2FIELD(qpB, "qp-b")
    DESCRIBE_C2FIELD(qpIEnable, "qp-i-enable")
    DESCRIBE_C2FIELD(qpPEnable, "qp-p-enable")
    DESCRIBE_C2FIELD(qpBEnable, "qp-b-enable")
})

DESCRIBE_C2STRUCT(QtiEncCapsVtDriverVersion, {
    DESCRIBE_C2FIELD(number, "number")
})

DESCRIBE_C2STRUCT(QtiEncCapsPreproc, {
    DESCRIBE_C2FIELD(maxDownscaleFactor, "max-downscale-factor")
    DESCRIBE_C2FIELD(rotation, "rotation")
})

DESCRIBE_C2STRUCT(QtiEncCapsTemporalLayers, {
    DESCRIBE_C2FIELD(maxPCount, "max-p-count")
    DESCRIBE_C2FIELD(maxBCount, "max-b-count")
})
#undef __C2_GENERATE_GLOBAL_VARS__

namespace {

template <typename T>
using C2P = C2InterfaceHelper::C2P<T>;

template <typename T>
static std::shared_ptr<T> AllocSharedString(const char* str) {
    size_t len = str ? (std::strlen(str) + 1) : 1;
    std::shared_ptr<T> ret = T::AllocShared(len);
    if (ret && str) {
        std::memcpy(ret->m.value, str, len);
    } else if (ret) {
        ret->m.value[0] = '\0';
    }
    return ret;
}

template <typename T>
struct Setter {
    using U = typename std::remove_reference<T>::type;
    static C2R NonStrictValueWithNoDeps(bool mayBlock __unused, C2P<U>& me __unused) {
        return C2R::Ok();
    }
    static C2R StrictValueWithNoDeps(bool mayBlock __unused, const C2P<U>& oldMe __unused, C2P<U>& me __unused) {
        return C2R::Ok();
    }
    static C2R NonStrictValuesWithNoDeps(bool mayBlock __unused, C2P<U>& me __unused) {
        return C2R::Ok();
    }
};

using android::C2AndroidMemoryUsage;

static C2R IntraRefreshTypeSetter(bool, const C2P<C2QtiEncIntraRefreshTypeTuning>& oldMe,
                                    C2P<C2QtiEncIntraRefreshTypeTuning>& me) {
    if (!me.F(me.v.value).supportsAtAll(me.v.value)) {
        const int32_t rejected = me.v.value;
        me.set().value = oldMe.v.value;
        return C2R(me.F(me.v.value).validatePossible(rejected));
    }
    return C2R::Ok();
}

static C2R IntraRefreshSetter(bool, C2P<C2StreamIntraRefreshTuning::output>& me) {
    // MediaFormat supplies only the period. Zero disables refresh.
    const float period = me.v.period;
    if (period > 0 && period < static_cast<float>(INT32_MAX)) {
        me.set().mode = C2Config::INTRA_REFRESH_ARBITRARY;
        me.set().period = std::ceil(period);
    } else {
        me.set().mode = C2Config::INTRA_REFRESH_DISABLED;
        me.set().period = 0;
    }
    return C2R::Ok();
}

static C2R TemporalLayeringSetter(bool, C2P<C2StreamTemporalLayeringTuning::output>& me) {
    if (!me.F(me.v.m.layerCount).supportsAtAll(me.v.m.layerCount)) {
        me.set().m.layerCount = 0;
    }
    if (me.v.m.bLayerCount >= me.v.m.layerCount ||
        !me.F(me.v.m.bLayerCount).supportsAtAll(me.v.m.bLayerCount)) {
        me.set().m.bLayerCount = 0;
    }
    return C2R::Ok();
}

static C2R SizeSetter(bool mayBlock __unused,
                      const C2P<C2StreamPictureSizeInfo::output>& oldMe,
                      C2P<C2StreamPictureSizeInfo::output>& me) {
    C2R res = C2R::Ok();
    if (!me.F(me.v.width).supportsAtAll(me.v.width)) {
        res = res.plus(C2SettingResultBuilder::BadValue(me.F(me.v.width)));
        me.set().width = oldMe.v.width;
    }
    if (!me.F(me.v.height).supportsAtAll(me.v.height)) {
        res = res.plus(C2SettingResultBuilder::BadValue(me.F(me.v.height)));
        me.set().height = oldMe.v.height;
    }
    return res;
}

static C2R EncSizeSetter(bool mayBlock __unused,
                         const C2P<C2StreamPictureSizeInfo::input>& oldMe,
                         C2P<C2StreamPictureSizeInfo::input>& me) {
    C2R res = C2R::Ok();
    if (!me.F(me.v.width).supportsAtAll(me.v.width)) {
        res = res.plus(C2SettingResultBuilder::BadValue(me.F(me.v.width)));
        me.set().width = oldMe.v.width;
    }
    if (!me.F(me.v.height).supportsAtAll(me.v.height)) {
        res = res.plus(C2SettingResultBuilder::BadValue(me.F(me.v.height)));
        me.set().height = oldMe.v.height;
    }
    return res;
}

static C2R EncCropSetter(bool mayBlock __unused,
                         C2P<C2StreamCropRectInfo::input>& me,
                         const C2P<C2StreamPictureSizeInfo::input>& size) {
    if (me.v.width == 0 || me.v.height == 0 ||
        uint64_t{me.v.left} + me.v.width > size.v.width ||
        uint64_t{me.v.top} + me.v.height > size.v.height) {
        me.set().left = 0;
        me.set().top = 0;
        me.set().width = size.v.width;
        me.set().height = size.v.height;
    }
    return C2R::Ok();
}

static void UpdateMaxPictureSize(C2StreamMaxPictureSizeTuning::output& limit,
                                 const C2StreamPictureSizeInfo::output& size, bool heic) {
    limit.width = heic ? size.width : std::max(limit.width, size.width);
    limit.height = heic ? size.height : std::max(limit.height, size.height);
}

template <bool Heic>
static C2R MaxPictureSizeSetter(bool mayBlock __unused,
                                const C2P<C2StreamMaxPictureSizeTuning::output>& oldMe,
                                C2P<C2StreamMaxPictureSizeTuning::output>& me,
                                const C2P<C2StreamPictureSizeInfo::output>& size) {
    C2R res = C2R::Ok();
    // A picture-size change also invokes this setter with the previous limits.
    // Let those grow automatically, but reject invalid changes to either field.
    if (!Heic && me.v.width != oldMe.v.width &&
        (me.v.width < size.v.width || !me.F(me.v.width).supportsAtAll(me.v.width))) {
        res = res.plus(C2SettingResultBuilder::BadValue(me.F(me.v.width)));
        me.set().width = oldMe.v.width;
    }
    if (!Heic && me.v.height != oldMe.v.height &&
        (me.v.height < size.v.height || !me.F(me.v.height).supportsAtAll(me.v.height))) {
        res = res.plus(C2SettingResultBuilder::BadValue(me.F(me.v.height)));
        me.set().height = oldMe.v.height;
    }
    UpdateMaxPictureSize(me.set(), size.v, Heic);
    return res;
}

template <CodecType Type, bool IsSecure>
static C2R MaxInputSizeSetter(bool mayBlock __unused,
                              C2P<C2StreamMaxBufferSizeInfo::input>& me,
                              const C2P<C2StreamPictureSizeInfo::output>& size,
                              const C2P<C2StreamMaxPictureSizeTuning::output>& maxSize) {
    const uint32_t calc = ComputeMaxInputBufferSize(
        Type, size.v.width, size.v.height, maxSize.v.width, maxSize.v.height,
        IsSecure, OpenC2VendorXML::Get().disableHdr(C2Component::KIND_DECODER));
    me.set().value = calc;
    return C2R::Ok();
}

static auto SelectMaxInputSizeSetter(CodecType type, bool isSecure) {
    switch (type) {
        case CodecType::AVC:
            return isSecure ? MaxInputSizeSetter<CodecType::AVC, true>
                            : MaxInputSizeSetter<CodecType::AVC, false>;
        case CodecType::HEVC:
            return isSecure ? MaxInputSizeSetter<CodecType::HEVC, true>
                            : MaxInputSizeSetter<CodecType::HEVC, false>;
        case CodecType::HEIC:
            return isSecure ? MaxInputSizeSetter<CodecType::HEIC, true>
                            : MaxInputSizeSetter<CodecType::HEIC, false>;
        case CodecType::VP8:
            return isSecure ? MaxInputSizeSetter<CodecType::VP8, true>
                            : MaxInputSizeSetter<CodecType::VP8, false>;
        case CodecType::VP9:
            return isSecure ? MaxInputSizeSetter<CodecType::VP9, true>
                            : MaxInputSizeSetter<CodecType::VP9, false>;
        case CodecType::MPEG2:
            return isSecure ? MaxInputSizeSetter<CodecType::MPEG2, true>
                            : MaxInputSizeSetter<CodecType::MPEG2, false>;
    }
    return MaxInputSizeSetter<CodecType::AVC, false>;
}

static C2R ColorAspectsSetter(bool mayBlock __unused,
                              C2P<C2StreamColorAspectsInfo::output>& me,
                              const C2P<C2StreamColorAspectsTuning::output>& def,
                              const C2P<C2StreamColorAspectsInfo::input>& coded) {
    me.set().range = (coded.v.range != C2Color::RANGE_UNSPECIFIED)
                         ? coded.v.range : def.v.range;
    me.set().primaries = (coded.v.primaries != C2Color::PRIMARIES_UNSPECIFIED)
                             ? coded.v.primaries : def.v.primaries;
    me.set().transfer = (coded.v.transfer != C2Color::TRANSFER_UNSPECIFIED)
                            ? coded.v.transfer : def.v.transfer;
    me.set().matrix = (coded.v.matrix != C2Color::MATRIX_UNSPECIFIED)
                          ? coded.v.matrix : def.v.matrix;
    return C2R::Ok();
}

static C2R DefaultColorAspectsSetter(bool mayBlock __unused,
                                     C2P<C2StreamColorAspectsTuning::output>& me) {
    if (me.v.range > C2Color::RANGE_OTHER) me.set().range = C2Color::RANGE_OTHER;
    if (me.v.primaries > C2Color::PRIMARIES_OTHER) me.set().primaries = C2Color::PRIMARIES_OTHER;
    if (me.v.transfer > C2Color::TRANSFER_OTHER) me.set().transfer = C2Color::TRANSFER_OTHER;
    if (me.v.matrix > C2Color::MATRIX_OTHER) me.set().matrix = C2Color::MATRIX_OTHER;
    return C2R::Ok();
}

static C2R CodedColorAspectsSetter(bool mayBlock __unused,
                                   C2P<C2StreamColorAspectsInfo::input>& me) {
    if (me.v.range > C2Color::RANGE_OTHER) me.set().range = C2Color::RANGE_OTHER;
    if (me.v.primaries > C2Color::PRIMARIES_OTHER) me.set().primaries = C2Color::PRIMARIES_OTHER;
    if (me.v.transfer > C2Color::TRANSFER_OTHER) me.set().transfer = C2Color::TRANSFER_OTHER;
    if (me.v.matrix > C2Color::MATRIX_OTHER) me.set().matrix = C2Color::MATRIX_OTHER;
    return C2R::Ok();
}

static C2R DecProfileLevelSetter(bool mayBlock __unused,
                                 C2P<C2StreamProfileLevelInfo::input>& me __unused) {
    return C2R::Ok();
}

static C2R EncProfileLevelSetter(bool mayBlock __unused,
                                 const C2P<C2StreamProfileLevelInfo::output>& oldMe,
                                 C2P<C2StreamProfileLevelInfo::output>& me) {
    C2R result = C2R::Ok();
    if (me.v.profile == C2Config::PROFILE_UNUSED) {
        me.set().profile = oldMe.v.profile;
    } else if (!me.F(me.v.profile).supportsAtAll(me.v.profile)) {
        result = result.plus(C2SettingResultBuilder::BadValue(me.F(me.v.profile)));
        me.set().profile = oldMe.v.profile;
    }
    if (me.v.level != C2Config::LEVEL_UNUSED && !me.F(me.v.level).supportsAtAll(me.v.level)) {
        result = result.plus(C2SettingResultBuilder::BadValue(me.F(me.v.level)));
        me.set().level = oldMe.v.level;
    }
    return result;
}

static bool ShouldAdvertise8BitInputUbwc() {
    const auto& cfg = OpenC2VendorXML::Get();
    return cfg.encInputUbwcUsage() && ((cfg.encLinearColorFormat() & 0x1) == 0);
}

template <bool IsHevc, bool IsHeic, bool IsSecure>
static C2R EncInputUsageSetter(bool /* mayBlock */,
                               C2P<C2StreamUsageTuning::input>& me,
                               const C2P<C2StreamProfileLevelInfo::output>& prof) {
    uint64_t usage = me.v.value | C2AndroidMemoryUsage::HW_CODEC_READ;
    if (IsSecure) {
        usage |= C2MemoryUsage::READ_PROTECTED;
    }
#ifdef OPENC2_MAINLINE
    (void)prof;
#else
    if (IsHeic) {
        usage &= ~(static_cast<uint64_t>(GRALLOC_USAGE_PRIVATE_ALLOC_UBWC) |
                   static_cast<uint64_t>(GRALLOC_USAGE_PRIVATE_10BIT));
        usage |= static_cast<uint64_t>(GRALLOC_USAGE_PRIVATE_HEIF);
    } else {
        const int32_t linearMask = OpenC2VendorXML::Get().encLinearColorFormat();
        const uint32_t p = static_cast<uint32_t>(prof.v.profile);
        const bool is10Bit = IsHevc &&
                             (p == C2Config::PROFILE_HEVC_MAIN_10 ||
                              p == C2Config::PROFILE_HEVC_MAIN_10_INTRA);
        if (is10Bit) {
            usage |= static_cast<uint64_t>(GRALLOC_USAGE_PRIVATE_10BIT);
            if (linearMask & 0x2) {
                usage &= ~static_cast<uint64_t>(GRALLOC_USAGE_PRIVATE_ALLOC_UBWC);
            } else {
                usage |= static_cast<uint64_t>(GRALLOC_USAGE_PRIVATE_ALLOC_UBWC);
            }
        } else {
            usage &= ~static_cast<uint64_t>(GRALLOC_USAGE_PRIVATE_10BIT);
            if (ShouldAdvertise8BitInputUbwc()) {
                usage |= static_cast<uint64_t>(GRALLOC_USAGE_PRIVATE_ALLOC_UBWC);
            } else {
                usage &= ~static_cast<uint64_t>(GRALLOC_USAGE_PRIVATE_ALLOC_UBWC);
            }
        }
    }
#endif
    me.set().value = usage;
    return C2R::Ok();
}

static uint64_t ComputeInitialEncInputUsage(CodecType codecType, bool isSecure) {
    uint64_t usage = C2AndroidMemoryUsage::HW_CODEC_READ;
    if (isSecure) {
        usage |= C2MemoryUsage::READ_PROTECTED;
    }
#ifdef OPENC2_MAINLINE
    (void)codecType;
#else
    if (codecType == CodecType::HEIC) {
        usage |= static_cast<uint64_t>(GRALLOC_USAGE_PRIVATE_HEIF);
    } else if (ShouldAdvertise8BitInputUbwc()) {
        usage |= static_cast<uint64_t>(GRALLOC_USAGE_PRIVATE_ALLOC_UBWC);
    }
#endif
    return usage;
}

}  // namespace

OpenC2Interface::OpenC2Interface(const CodecDescriptor& desc,
                               std::shared_ptr<C2ReflectorHelper> reflector)
    : C2InterfaceHelper(reflector), mDesc(desc) {
    setDerivedInstance(this);
    initCommonParams();
    if (mDesc.kind == C2Component::KIND_DECODER) {
        initDecoderParams();
    } else if (mDesc.kind == C2Component::KIND_ENCODER) {
        initEncoderParams();
    }
}

void OpenC2Interface::initCommonParams() {
    addParameter(
        DefineParam(mDomain, C2_PARAMKEY_COMPONENT_DOMAIN)
            .withConstValue(new C2ComponentDomainSetting(mDesc.domain))
            .build());

    addParameter(
        DefineParam(mKind, C2_PARAMKEY_COMPONENT_KIND)
            .withConstValue(new C2ComponentKindSetting(mDesc.kind))
            .build());

    addParameter(
        DefineParam(mApiFeatures, C2_PARAMKEY_API_FEATURES)
            .withConstValue(new C2ApiFeaturesSetting(C2Config::api_feature_t(
                C2Config::API_REFLECTION |
                C2Config::API_VALUES |
                C2Config::API_CURRENT_VALUES |
                C2Config::API_DEPENDENCY)))
            .build());

    const bool isDecoder = mDesc.kind == C2Component::KIND_DECODER;
    const bool isEncoder = mDesc.kind == C2Component::KIND_ENCODER;
    if (!isDecoder && !isEncoder) return;

    auto needed = C2ResourcesNeededTuning::AllocShared(1);
    needed->m.values[0] = C2SystemResourceStruct(kVidcSessionResource, CONST, 1);
    addParameter(
        DefineParam(mResourcesNeeded, C2_PARAMKEY_RESOURCES_NEEDED)
            .withConstValue(needed)
            .build());

    addParameter(
        DefineParam(mInputFormat, C2_PARAMKEY_INPUT_STREAM_BUFFER_TYPE)
            .withConstValue(new C2StreamBufferTypeSetting::input(
                0u, isDecoder ? C2BufferData::LINEAR : C2BufferData::GRAPHIC))
            .build());

    addParameter(
        DefineParam(mOutputFormat, C2_PARAMKEY_OUTPUT_STREAM_BUFFER_TYPE)
            .withConstValue(new C2StreamBufferTypeSetting::output(
                0u, isEncoder ? C2BufferData::LINEAR : C2BufferData::GRAPHIC))
            .build());

    addParameter(
        DefineParam(mInputMediaType, C2_PARAMKEY_INPUT_MEDIA_TYPE)
            .withConstValue(AllocSharedString<C2PortMediaTypeSetting::input>(
                isDecoder ? mDesc.mediaType.c_str() : "video/raw"))
            .build());

    addParameter(
        DefineParam(mOutputMediaType, C2_PARAMKEY_OUTPUT_MEDIA_TYPE)
            .withConstValue(AllocSharedString<C2PortMediaTypeSetting::output>(
                isEncoder ? mDesc.mediaType.c_str() : "video/raw"))
            .build());

    addParameter(
        DefineParam(mSecureMode, C2_PARAMKEY_SECURE_MODE)
            .withConstValue(new C2SecureModeTuning(
                mDesc.isSecure ? C2Config::SM_READ_PROTECTED : C2Config::SM_UNPROTECTED))
            .build());

    addParameter(
        DefineParam(mOperatingRate, C2_PARAMKEY_OPERATING_RATE)
            .withDefault(new C2OperatingRateTuning(30.0f))
            .withFields({C2F(mOperatingRate, value).any()})
            .withSetter(Setter<decltype(*mOperatingRate)>::NonStrictValueWithNoDeps)
            .build());

    addParameter(
        DefineParam(mPriority, C2_PARAMKEY_PRIORITY)
            .withDefault(new C2RealTimePriorityTuning(1))
            .withFields({C2F(mPriority, value).any()})
            .withSetter(Setter<decltype(*mPriority)>::NonStrictValueWithNoDeps)
            .build());

    addParameter(
        DefineParam(mLowLatency, C2_PARAMKEY_LOW_LATENCY_MODE)
            .withDefault(new C2GlobalLowLatencyModeTuning(mDesc.isLowLatency))
            .withFields({C2F(mLowLatency, value).oneOf({false, true})})
            .withSetter(Setter<decltype(*mLowLatency)>::NonStrictValueWithNoDeps)
            .build());

    addParameter(
        DefineParam(mDefaultColorAspects, C2_PARAMKEY_DEFAULT_COLOR_ASPECTS)
            .withDefault(new C2StreamColorAspectsTuning::output(
                0u, C2Color::RANGE_UNSPECIFIED, C2Color::PRIMARIES_UNSPECIFIED,
                C2Color::TRANSFER_UNSPECIFIED, C2Color::MATRIX_UNSPECIFIED))
            .withFields({
                C2F(mDefaultColorAspects, range).inRange(C2Color::RANGE_UNSPECIFIED, C2Color::RANGE_OTHER),
                C2F(mDefaultColorAspects, primaries).inRange(C2Color::PRIMARIES_UNSPECIFIED, C2Color::PRIMARIES_OTHER),
                C2F(mDefaultColorAspects, transfer).inRange(C2Color::TRANSFER_UNSPECIFIED, C2Color::TRANSFER_OTHER),
                C2F(mDefaultColorAspects, matrix).inRange(C2Color::MATRIX_UNSPECIFIED, C2Color::MATRIX_OTHER),
            })
            .withSetter(DefaultColorAspectsSetter)
            .build());

    addParameter(
        DefineParam(mCodedColorAspects, C2_PARAMKEY_VUI_COLOR_ASPECTS)
            .withDefault(new C2StreamColorAspectsInfo::input(
                0u, C2Color::RANGE_UNSPECIFIED, C2Color::PRIMARIES_UNSPECIFIED,
                C2Color::TRANSFER_UNSPECIFIED, C2Color::MATRIX_UNSPECIFIED))
            .withFields({
                C2F(mCodedColorAspects, range).inRange(C2Color::RANGE_UNSPECIFIED, C2Color::RANGE_OTHER),
                C2F(mCodedColorAspects, primaries).inRange(C2Color::PRIMARIES_UNSPECIFIED, C2Color::PRIMARIES_OTHER),
                C2F(mCodedColorAspects, transfer).inRange(C2Color::TRANSFER_UNSPECIFIED, C2Color::TRANSFER_OTHER),
                C2F(mCodedColorAspects, matrix).inRange(C2Color::MATRIX_UNSPECIFIED, C2Color::MATRIX_OTHER),
            })
            .withSetter(CodedColorAspectsSetter)
            .build());

    addParameter(
        DefineParam(mColorAspects, C2_PARAMKEY_COLOR_ASPECTS)
            .withDefault(new C2StreamColorAspectsInfo::output(
                0u, C2Color::RANGE_UNSPECIFIED, C2Color::PRIMARIES_UNSPECIFIED,
                C2Color::TRANSFER_UNSPECIFIED, C2Color::MATRIX_UNSPECIFIED))
            .withFields({
                C2F(mColorAspects, range).inRange(C2Color::RANGE_UNSPECIFIED, C2Color::RANGE_OTHER),
                C2F(mColorAspects, primaries).inRange(C2Color::PRIMARIES_UNSPECIFIED, C2Color::PRIMARIES_OTHER),
                C2F(mColorAspects, transfer).inRange(C2Color::TRANSFER_UNSPECIFIED, C2Color::TRANSFER_OTHER),
                C2F(mColorAspects, matrix).inRange(C2Color::MATRIX_UNSPECIFIED, C2Color::MATRIX_OTHER),
            })
            .withSetter(ColorAspectsSetter, mDefaultColorAspects, mCodedColorAspects)
            .build());
}

void OpenC2Interface::initDecoderParams() {
    // Decoder input.delay is always 0.
    addParameter(
        DefineParam(mActualInputDelay, C2_PARAMKEY_INPUT_DELAY)
            .withConstValue(new C2PortActualDelayTuning::input(0u))
            .build());

    const uint32_t initOutDelay = InitialDecoderDelay(mDesc.isSecure, mDesc.isLowLatency);
    addParameter(
        DefineParam(mActualOutputDelay, C2_PARAMKEY_OUTPUT_DELAY)
            .withDefault(new C2PortActualDelayTuning::output(initOutDelay))
            .withFields({C2F(mActualOutputDelay, value).inRange(0u, 32u)})
            .withSetter(Setter<decltype(*mActualOutputDelay)>::StrictValueWithNoDeps)
            .build());

    addParameter(
        DefineParam(mPipelineDelay, C2_PARAMKEY_PIPELINE_DELAY)
            .withConstValue(new C2ActualPipelineDelayTuning(0u))
            .build());

    C2Allocator::id_t inputAllocators[] = {
#ifdef OPENC2_USE_DMA_HEAP
        static_cast<C2Allocator::id_t>(android::C2PlatformAllocatorStore::DMABUFHEAP),
#else
        static_cast<C2Allocator::id_t>(android::C2PlatformAllocatorStore::ION),
#endif
    };
    C2Allocator::id_t outputAllocators[] = {
        static_cast<C2Allocator::id_t>(android::C2PlatformAllocatorStore::GRALLOC),
    };
    C2BlockPool::local_id_t outputPoolIds[] = {C2BlockPool::BASIC_GRAPHIC};

    addParameter(
        DefineParam(mInputAllocators, C2_PARAMKEY_INPUT_ALLOCATORS)
            .withDefault(C2PortAllocatorsTuning::input::AllocShared(inputAllocators))
            .withFields({C2F(mInputAllocators, m.values[0]).any(),
                         C2F(mInputAllocators, m.values).inRange(0, 1)})
            .withSetter(Setter<C2PortAllocatorsTuning::input>::NonStrictValuesWithNoDeps)
            .build());

    addParameter(
        DefineParam(mOutputAllocators, C2_PARAMKEY_OUTPUT_ALLOCATORS)
            .withDefault(C2PortAllocatorsTuning::output::AllocShared(outputAllocators))
            .withFields({C2F(mOutputAllocators, m.values[0]).any(),
                         C2F(mOutputAllocators, m.values).inRange(0, 1)})
            .withSetter(Setter<C2PortAllocatorsTuning::output>::NonStrictValuesWithNoDeps)
            .build());

    addParameter(
        DefineParam(mOutputBlockPools, C2_PARAMKEY_OUTPUT_BLOCK_POOLS)
            .withDefault(C2PortBlockPoolsTuning::output::AllocShared(outputPoolIds))
            .withFields({C2F(mOutputBlockPools, m.values[0]).any(),
                         C2F(mOutputBlockPools, m.values).inRange(0, 1)})
            .withSetter(Setter<C2PortBlockPoolsTuning::output>::NonStrictValuesWithNoDeps)
            .build());

    uint64_t inUsage = mDesc.isSecure
                           ? (C2MemoryUsage::READ_PROTECTED | C2AndroidMemoryUsage::HW_CODEC_READ)
                           : (C2MemoryUsage::CPU_WRITE | C2AndroidMemoryUsage::HW_CODEC_READ);
    uint64_t outUsage = mDesc.isSecure
                            ? (C2MemoryUsage::READ_PROTECTED | C2AndroidMemoryUsage::HW_CODEC_WRITE)
                            : C2AndroidMemoryUsage::HW_CODEC_WRITE;

    addParameter(
        DefineParam(mInputUsage, C2_PARAMKEY_INPUT_STREAM_USAGE)
            .withConstValue(new C2StreamUsageTuning::input(0u, inUsage))
            .build());

    addParameter(
        DefineParam(mOutputUsage, C2_PARAMKEY_OUTPUT_STREAM_USAGE)
            .withDefault(new C2StreamUsageTuning::output(0u, outUsage))
            .withFields({C2F(mOutputUsage, value).any()})
            .withSetter(Setter<decltype(*mOutputUsage)>::NonStrictValueWithNoDeps)
            .build());

    addParameter(
        DefineParam(mDecSize, C2_PARAMKEY_PICTURE_SIZE)
            .withDefault(new C2StreamPictureSizeInfo::output(0u, 320, 240))
            .withFields({
                C2F(mDecSize, width).inRange(mDesc.minWidth, mDesc.maxWidth, 2),
                C2F(mDecSize, height).inRange(mDesc.minHeight, mDesc.maxHeight, 2),
            })
            .withSetter(SizeSetter)
            .build());

    const bool heic = mDesc.codecType == CodecType::HEIC;
    addParameter(
        DefineParam(mMaxSize, C2_PARAMKEY_MAX_PICTURE_SIZE)
            .withDefault(new C2StreamMaxPictureSizeTuning::output(
                    0u, heic ? mDecSize->width : 1920u, heic ? mDecSize->height : 1080u))
            .withFields({
                C2F(mMaxSize, width).inRange(mDesc.minWidth, mDesc.maxWidth, 2),
                C2F(mMaxSize, height).inRange(mDesc.minHeight, mDesc.maxHeight, 2),
            })
            .withSetter(heic ? MaxPictureSizeSetter<true> : MaxPictureSizeSetter<false>, mDecSize)
            .build());

    addParameter(
        DefineParam(mDecCrop, C2_PARAMKEY_CROP_RECT)
            .withDefault(new C2StreamCropRectInfo::output(0u, C2Rect(320, 240)))
            .withFields({
                C2F(mDecCrop, width).inRange(0, mDesc.maxWidth),
                C2F(mDecCrop, height).inRange(0, mDesc.maxHeight),
                C2F(mDecCrop, left).inRange(0, mDesc.maxWidth),
                C2F(mDecCrop, top).inRange(0, mDesc.maxHeight),
            })
            .withSetter(Setter<decltype(*mDecCrop)>::StrictValueWithNoDeps)
            .build());

    const uint32_t initMaxInBytes = ComputeMaxInputBufferSize(
        mDesc.codecType, mDecSize->width, mDecSize->height,
        mMaxSize->width, mMaxSize->height, mDesc.isSecure,
        OpenC2VendorXML::Get().disableHdr(C2Component::KIND_DECODER));
    addParameter(
        DefineParam(mInputMaxBufSize, C2_PARAMKEY_INPUT_MAX_BUFFER_SIZE)
            .withDefault(new C2StreamMaxBufferSizeInfo::input(0u, initMaxInBytes))
            .withFields({C2F(mInputMaxBufSize, value).any()})
            .withSetter(SelectMaxInputSizeSetter(mDesc.codecType, mDesc.isSecure),
                        mDecSize, mMaxSize)
            .build());

    addParameter(
        DefineParam(mDecPixelFormat, C2_PARAMKEY_PIXEL_FORMAT)
            .withDefault(new C2StreamPixelFormatInfo::output(0u, PixFmt::HAL_YCBCR_420_888))
            .withFields({C2F(mDecPixelFormat, value).oneOf({
                PixFmt::HAL_YCBCR_420_888,
                PixFmt::HAL_IMPL_DEFINED,
                PixFmt::HAL_YCBCR_P010,
                PixFmt::VENUS_NV12,
                PixFmt::VENUS_NV12_UBWC,
                PixFmt::VENUS_TP10_UBWC,
                PixFmt::VENUS_P010,
            })})
            .withSetter(Setter<decltype(*mDecPixelFormat)>::NonStrictValueWithNoDeps)
            .build());

    addParameter(
        DefineParam(mDecFrameRate, C2_PARAMKEY_FRAME_RATE)
            .withDefault(new C2StreamFrameRateInfo::output(0u, 30.0f))
            .withFields({C2F(mDecFrameRate, value).inRange(1.0f, static_cast<float>(mDesc.maxFrameRate))})
            .withSetter(Setter<decltype(*mDecFrameRate)>::NonStrictValueWithNoDeps)
            .build());

    const HardwareCaps hwCaps = ProbeHardwareCaps(mDesc.kind, mDesc.codecType, mDesc.isSecure);
    addParameter(
        DefineParam(mDecProfileLevel, C2_PARAMKEY_PROFILE_LEVEL)
            .withDefault(new C2StreamProfileLevelInfo::input(
                0u, static_cast<C2Config::profile_t>(hwCaps.defaultProfile), C2Config::LEVEL_UNUSED))
            .withFields({
                C2F(mDecProfileLevel, profile).oneOf(hwCaps.supportedProfiles),
                C2F(mDecProfileLevel, level).oneOf(hwCaps.supportedLevels),
            })
            .withSetter(DecProfileLevelSetter)
            .build());

    addParameter(
        DefineParam(mOutputDataSpace, C2_PARAMKEY_DATA_SPACE)
            .withDefault(new C2StreamDataSpaceInfo::output(0u, 0u))
            .withFields({C2F(mOutputDataSpace, value).any()})
            .withSetter(Setter<decltype(*mOutputDataSpace)>::NonStrictValueWithNoDeps)
            .build());

    addParameter(
        DefineParam(mDecHdrStatic, C2_PARAMKEY_HDR_STATIC_INFO)
            .withDefault(new C2StreamHdrStaticInfo::output(0u))
            .withFields({
                C2F(mDecHdrStatic, mastering.red.x).any(),
                C2F(mDecHdrStatic, mastering.red.y).any(),
                C2F(mDecHdrStatic, mastering.green.x).any(),
                C2F(mDecHdrStatic, mastering.green.y).any(),
                C2F(mDecHdrStatic, mastering.blue.x).any(),
                C2F(mDecHdrStatic, mastering.blue.y).any(),
                C2F(mDecHdrStatic, mastering.white.x).any(),
                C2F(mDecHdrStatic, mastering.white.y).any(),
                C2F(mDecHdrStatic, mastering.maxLuminance).any(),
                C2F(mDecHdrStatic, mastering.minLuminance).any(),
                C2F(mDecHdrStatic, maxCll).any(),
                C2F(mDecHdrStatic, maxFall).any(),
            })
            .withSetter(Setter<decltype(*mDecHdrStatic)>::NonStrictValuesWithNoDeps)
            .build());

    if (mDesc.codecType == CodecType::HEVC || mDesc.codecType == CodecType::VP9) {
        addParameter(
            DefineParam(mDecHdr10Plus, C2_PARAMKEY_OUTPUT_HDR10_PLUS_INFO)
                .withDefault(C2StreamHdr10PlusInfo::output::AllocShared(0, 0u))
                .withFields({C2F(mDecHdr10Plus, m.value).any()})
                .withSetter(Setter<decltype(*mDecHdr10Plus)>::NonStrictValuesWithNoDeps)
                .build());

        auto defHdrDyn = C2StreamHdrDynamicMetadataInfo::output::AllocShared(
            0, 0u, C2Config::HDR_DYNAMIC_METADATA_TYPE_SMPTE_2094_40);
        addParameter(
            DefineParam(mDecHdrDynamic, C2_PARAMKEY_OUTPUT_HDR_DYNAMIC_INFO)
                .withDefault(defHdrDyn)
                .withFields({
                    C2F(mDecHdrDynamic, m.type_).oneOf({
                        C2Config::HDR_DYNAMIC_METADATA_TYPE_SMPTE_2094_40,
                    }),
                    C2F(mDecHdrDynamic, m.data).any(),
                })
                .withSetter(Setter<decltype(*mDecHdrDynamic)>::NonStrictValuesWithNoDeps)
                .build());
    }

    addParameter(
        DefineParam(mDecThumbnailMode, "qti-ext-dec-thumbnail-mode")
            .withDefault(new C2QtiDecThumbnailModeTuning(0))
            .withFields({C2F(mDecThumbnailMode, value).inRange(0, 1)})
            .withSetter(Setter<decltype(*mDecThumbnailMode)>::NonStrictValueWithNoDeps)
            .build());

    addParameter(
        DefineParam(mDecForceNonUbwc, "qti-ext-dec-forceNonUBWC")
            .withDefault(new C2QtiDecForceNonUbwcTuning(0))
            .withFields({C2F(mDecForceNonUbwc, value).inRange(0, 1)})
            .withSetter(Setter<decltype(*mDecForceNonUbwc)>::NonStrictValueWithNoDeps)
            .build());

    addParameter(
        DefineParam(mDecHeifMode, "qti-ext-dec-heif-mode")
            .withDefault(new C2QtiDecHeifModeTuning(0))
            .withFields({C2F(mDecHeifMode, value).inRange(0, 1)})
            .withSetter(Setter<decltype(*mDecHeifMode)>::NonStrictValueWithNoDeps)
            .build());

    addParameter(
        DefineParam(mDecDropCorrupt, "qti-ext-dec-drop-corrupt")
            .withDefault(new C2QtiDecDropCorruptTuning(0))
            .withFields({C2F(mDecDropCorrupt, value).inRange(0, 1)})
            .withSetter(Setter<decltype(*mDecDropCorrupt)>::NonStrictValueWithNoDeps)
            .build());

    addParameter(
        DefineParam(mDecTimestampReorder, "qti-ext-dec-timestamp-reorder")
            .withDefault(new C2QtiDecTimestampReorderTuning(1))
            .withFields({C2F(mDecTimestampReorder, value).inRange(0, 1)})
            .withSetter(Setter<decltype(*mDecTimestampReorder)>::NonStrictValueWithNoDeps)
            .build());

    // Lahaina / Kona extended decoder vendor parameters
    addParameter(
        DefineParam(mDecFramePackS3d, "qti-ext-dec-frame-pack-s3d")
            .withDefault(new C2QtiDecFramePackS3dInfo(0))
            .withFields({C2F(mDecFramePackS3d, value).any()})
            .withSetter(Setter<decltype(*mDecFramePackS3d)>::NonStrictValueWithNoDeps)
            .build());
    addParameter(
        DefineParam(mDecPanScan, "qti-ext-dec-panscan")
            .withDefault(new C2QtiDecPanScanInfo(0))
            .withFields({C2F(mDecPanScan, value).any()})
            .withSetter(Setter<decltype(*mDecPanScan)>::NonStrictValueWithNoDeps)
            .build());
    addParameter(
        DefineParam(mDecConcealedMb, "qti-ext-dec-concealed-mb")
            .withDefault(new C2QtiDecConcealedMbInfo(0))
            .withFields({C2F(mDecConcealedMb, value).any()})
            .withSetter(Setter<decltype(*mDecConcealedMb)>::NonStrictValueWithNoDeps)
            .build());
    addParameter(
        DefineParam(mDecRecoverySei, "qti-ext-dec-info-sei_recovery")
            .withDefault(new C2QtiDecRecoverySeiInfo(0))
            .withFields({C2F(mDecRecoverySei, value).any()})
            .withSetter(Setter<decltype(*mDecRecoverySei)>::NonStrictValueWithNoDeps)
            .build());
    addParameter(
        DefineParam(mDecDts, "qti-ext-dec-dts")
            .withDefault(new C2QtiDecDtsInfo(0))
            .withFields({C2F(mDecDts, value).any()})
            .withSetter(Setter<decltype(*mDecDts)>::NonStrictValueWithNoDeps)
            .build());
    addParameter(
        DefineParam(mDecInterlace, "qti-ext-dec-info-interlace")
            .withDefault(new C2QtiDecInterlaceInfo(0))
            .withFields({C2F(mDecInterlace, value).any()})
            .withSetter(Setter<decltype(*mDecInterlace)>::NonStrictValueWithNoDeps)
            .build());
    addParameter(
        DefineParam(mDecScalar, "qti-ext-down-scalar")
            .withDefault(new C2QtiDecScalarTuning(0))
            .withFields({C2F(mDecScalar, value).inRange(0, 1)})
            .withSetter(Setter<decltype(*mDecScalar)>::NonStrictValueWithNoDeps)
            .build());
    addParameter(
        DefineParam(mDecNalLength, "qti-ext-dec-nal-length")
            .withDefault(new C2QtiDecNalLengthTuning(0))
            .withFields({C2F(mDecNalLength, value).oneOf(
                !mDesc.isSecure && (mDesc.codecType == CodecType::AVC || mDesc.codecType == CodecType::HEVC)
                    ? std::vector<int32_t>{0, 4} : std::vector<int32_t>{0})})
            .withSetter(Setter<decltype(*mDecNalLength)>::NonStrictValueWithNoDeps)
            .build());
    addParameter(
        DefineParam(mDecDeinterlace, "qti-ext-dec-deinterlace")
            .withDefault(new C2QtiDecDeinterlaceTuning(0))
            .withFields({C2F(mDecDeinterlace, value).inRange(0, 1)})
            .withSetter(Setter<decltype(*mDecDeinterlace)>::NonStrictValueWithNoDeps)
            .build());
    addParameter(
        DefineParam(mDecRenderFrameRate, "qti-ext-dec-output-render-frame-rate")
            .withDefault(new C2QtiDecRenderFrameRateTuning(0.0f))
            .withFields({C2F(mDecRenderFrameRate, value).inRange(0.0f, 960.0f)})
            .withSetter(Setter<decltype(*mDecRenderFrameRate)>::NonStrictValueWithNoDeps)
            .build());
    addParameter(
        DefineParam(mDecVideoRefreshRate, "qti-ext-dec-video-refresh-rate")
            .withDefault(new C2QtiDecVideoRefreshRateTuning(0.0f))
            .withFields({C2F(mDecVideoRefreshRate, value).any()})
            .withSetter(Setter<decltype(*mDecVideoRefreshRate)>::NonStrictValueWithNoDeps)
            .build());
    addParameter(
        DefineParam(mDecCapsVtDriverVersion, "qti-ext-dec-caps-vt-driver-version")
            .withConstValue(new C2QtiDecCapsVtDriverVersionInfo(65536))
            .build());

    addParameter(
        DefineParam(mDecPictureOrder, "qti-ext-dec-picture-order")
            .withDefault(new C2QtiDecPictureOrderTuning(0))
            .withFields({C2F(mDecPictureOrder, enable).inRange(0, 1)})
            .withSetter(Setter<decltype(*mDecPictureOrder)>::NonStrictValueWithNoDeps)
            .build());
}

void OpenC2Interface::initEncoderParams() {
    addParameter(
        DefineParam(mActualInputDelay, C2_PARAMKEY_INPUT_DELAY)
            .withDefault(new C2PortActualDelayTuning::input(0u))
            .withFields({C2F(mActualInputDelay, value).inRange(0u, 16u)})
            .withSetter(Setter<decltype(*mActualInputDelay)>::StrictValueWithNoDeps)
            .build());

    addParameter(
        DefineParam(mActualOutputDelay, C2_PARAMKEY_OUTPUT_DELAY)
            .withDefault(new C2PortActualDelayTuning::output(4u))
            .withFields({C2F(mActualOutputDelay, value).inRange(0u, 4u)})
            .withSetter(Setter<decltype(*mActualOutputDelay)>::NonStrictValueWithNoDeps)
            .build());

    addParameter(
        DefineParam(mPipelineDelay, C2_PARAMKEY_PIPELINE_DELAY)
            .withConstValue(new C2ActualPipelineDelayTuning(0u))
            .build());

    C2Allocator::id_t inputAllocators[] = {
        static_cast<C2Allocator::id_t>(android::C2PlatformAllocatorStore::GRALLOC),
    };
    C2Allocator::id_t outputAllocators[] = {
#ifdef OPENC2_USE_DMA_HEAP
        static_cast<C2Allocator::id_t>(android::C2PlatformAllocatorStore::DMABUFHEAP),
#else
        static_cast<C2Allocator::id_t>(android::C2PlatformAllocatorStore::ION),
#endif
    };
    C2BlockPool::local_id_t outputPoolIds[] = {C2BlockPool::BASIC_LINEAR};

    addParameter(
        DefineParam(mInputAllocators, C2_PARAMKEY_INPUT_ALLOCATORS)
            .withDefault(C2PortAllocatorsTuning::input::AllocShared(inputAllocators))
            .withFields({C2F(mInputAllocators, m.values[0]).any(),
                         C2F(mInputAllocators, m.values).inRange(0, 1)})
            .withSetter(Setter<C2PortAllocatorsTuning::input>::NonStrictValuesWithNoDeps)
            .build());

    addParameter(
        DefineParam(mOutputAllocators, C2_PARAMKEY_OUTPUT_ALLOCATORS)
            .withDefault(C2PortAllocatorsTuning::output::AllocShared(outputAllocators))
            .withFields({C2F(mOutputAllocators, m.values[0]).any(),
                         C2F(mOutputAllocators, m.values).inRange(0, 1)})
            .withSetter(Setter<C2PortAllocatorsTuning::output>::NonStrictValuesWithNoDeps)
            .build());

    addParameter(
        DefineParam(mOutputBlockPools, C2_PARAMKEY_OUTPUT_BLOCK_POOLS)
            .withDefault(C2PortBlockPoolsTuning::output::AllocShared(outputPoolIds))
            .withFields({C2F(mOutputBlockPools, m.values[0]).any(),
                         C2F(mOutputBlockPools, m.values).inRange(0, 1)})
            .withSetter(Setter<C2PortBlockPoolsTuning::output>::NonStrictValuesWithNoDeps)
            .build());

    const HardwareCaps hwCaps = ProbeHardwareCaps(mDesc.kind, mDesc.codecType, mDesc.isSecure);
    mDesc.maxBitrate = std::min(mDesc.maxBitrate, hwCaps.maxBitrate);
    const uint32_t maxBitrate = mDesc.maxBitrate;
    const int32_t minQpBound = hwCaps.minQp;
    const int32_t maxQpBound = hwCaps.maxQp;
    const uint32_t maxHierLayers = std::max<uint32_t>(1u, hwCaps.maxHierPLayers);

    uint64_t encOutUsage = mDesc.isSecure
                               ? (C2MemoryUsage::READ_PROTECTED | C2AndroidMemoryUsage::HW_CODEC_WRITE)
                               : (C2MemoryUsage::CPU_READ | C2MemoryUsage::CPU_WRITE);
    addParameter(
        DefineParam(mOutputUsage, C2_PARAMKEY_OUTPUT_STREAM_USAGE)
            .withConstValue(new C2StreamUsageTuning::output(0u, encOutUsage))
            .build());

    addParameter(
        DefineParam(mEncSize, C2_PARAMKEY_PICTURE_SIZE)
            .withDefault(new C2StreamPictureSizeInfo::input(0u, 1280, 720))
            .withFields({
                C2F(mEncSize, width).inRange(mDesc.minWidth, mDesc.maxWidth, 2),
                C2F(mEncSize, height).inRange(mDesc.minHeight, mDesc.maxHeight, 2),
            })
            .withSetter(EncSizeSetter)
            .build());

    std::vector<uint32_t> encPixFmts = {
        PixFmt::HAL_RGBA_8888,
        PixFmt::HAL_YV12,
        PixFmt::HAL_YCRCB_420_SP /* 0x11 */,
        PixFmt::HAL_YCBCR_420_888,
        PixFmt::HAL_IMPL_DEFINED,
#ifndef OPENC2_MAINLINE
        PixFmt::VENUS_NV12,
        PixFmt::VENUS_NV12_UBWC,
#endif
    };
#ifndef OPENC2_MAINLINE
    const bool encSupports10Bit =
        (mDesc.codecType == CodecType::HEVC || mDesc.codecType == CodecType::HEIC) &&
        !OpenC2VendorXML::Get().encDisable10BitHevc();
    if (encSupports10Bit) {
        encPixFmts.push_back(PixFmt::VENUS_TP10_UBWC);
        encPixFmts.push_back(PixFmt::VENUS_P010);
    }
#endif
    addParameter(
        DefineParam(mEncPixelFormat, C2_PARAMKEY_PIXEL_FORMAT)
            .withDefault(new C2StreamPixelFormatInfo::input(0u, PixFmt::HAL_YCBCR_420_888))
            .withFields({C2F(mEncPixelFormat, value).oneOf(encPixFmts)})
            .withSetter(Setter<decltype(*mEncPixelFormat)>::NonStrictValueWithNoDeps)
            .build());

    addParameter(
        DefineParam(mEncFrameRate, C2_PARAMKEY_FRAME_RATE)
            .withDefault(new C2StreamFrameRateInfo::input(0u, 30.0f))
            .withFields({C2F(mEncFrameRate, value).inRange(1.0f, static_cast<float>(mDesc.maxFrameRate))})
            .withSetter(Setter<decltype(*mEncFrameRate)>::NonStrictValueWithNoDeps)
            .build());

    addParameter(
        DefineParam(mBitrate, C2_PARAMKEY_BITRATE)
            .withDefault(new C2StreamBitrateInfo::output(0u, 4000000u))
            .withFields({C2F(mBitrate, value).inRange(1u, maxBitrate)})
            .withSetter(Setter<decltype(*mBitrate)>::NonStrictValueWithNoDeps)
            .build());

    addParameter(
        DefineParam(mBitrateMode, C2_PARAMKEY_BITRATE_MODE)
            .withDefault(new C2StreamBitrateModeTuning::output(
                0u, mDesc.isCqMode ? C2Config::BITRATE_IGNORE : C2Config::BITRATE_VARIABLE))
            .withFields({C2F(mBitrateMode, value).oneOf({
                C2Config::BITRATE_VARIABLE,
                C2Config::BITRATE_CONST,
                C2Config::BITRATE_CONST_SKIP_ALLOWED,
                C2Config::BITRATE_IGNORE,
            })})
            .withSetter(Setter<decltype(*mBitrateMode)>::NonStrictValueWithNoDeps)
            .build());

    addParameter(
        DefineParam(mSyncFramePeriod, C2_PARAMKEY_SYNC_FRAME_INTERVAL)
            .withDefault(new C2StreamSyncFrameIntervalTuning::output(0u, 1000000))
            .withFields({C2F(mSyncFramePeriod, value).any()})
            .withSetter(Setter<decltype(*mSyncFramePeriod)>::NonStrictValueWithNoDeps)
            .build());

    addParameter(
        DefineParam(mRequestSync, C2_PARAMKEY_REQUEST_SYNC_FRAME)
            .withDefault(new C2StreamRequestSyncFrameTuning::output(0u, C2_FALSE))
            .withFields({C2F(mRequestSync, value).oneOf({C2_FALSE, C2_TRUE})})
            .withSetter(Setter<decltype(*mRequestSync)>::NonStrictValueWithNoDeps)
            .build());

    addParameter(
        DefineParam(mIntraRefresh, C2_PARAMKEY_INTRA_REFRESH)
            .withDefault(new C2StreamIntraRefreshTuning::output(
                0u, C2Config::INTRA_REFRESH_DISABLED, 0.0f))
            .withFields({
                C2F(mIntraRefresh, mode).oneOf({
                    C2Config::INTRA_REFRESH_DISABLED,
                    C2Config::INTRA_REFRESH_ARBITRARY,
                }),
                C2F(mIntraRefresh, period).any(),
            })
            .withSetter(IntraRefreshSetter)
            .build());

    // Random (0) or cyclic (1). Only a positive standard period enables refresh.
    addParameter(
        DefineParam(mEncIntraRefreshType, "qti-ext-enc-intra-refresh-type")
            .withDefault(new C2QtiEncIntraRefreshTypeTuning(1))
            .withFields({C2F(mEncIntraRefreshType, value).oneOf({0, 1})})
            .withSetter(IntraRefreshTypeSetter)
            .build());

    addParameter(
        DefineParam(mQuality, C2_PARAMKEY_QUALITY)
            .withDefault(new C2StreamQualityTuning::output(0u, 80))
            .withFields({C2F(mQuality, value).inRange(0, 100)})
            .withSetter(Setter<decltype(*mQuality)>::NonStrictValueWithNoDeps)
            .build());

    const HardwareCaps encHwCaps = ProbeHardwareCaps(mDesc.kind, mDesc.codecType, mDesc.isSecure);
    addParameter(
        DefineParam(mEncProfileLevel, C2_PARAMKEY_PROFILE_LEVEL)
            .withDefault(new C2StreamProfileLevelInfo::output(
                0u, static_cast<C2Config::profile_t>(encHwCaps.defaultProfile), C2Config::LEVEL_UNUSED))
            .withFields({
                C2F(mEncProfileLevel, profile).oneOf(encHwCaps.supportedProfiles),
                C2F(mEncProfileLevel, level).oneOf(encHwCaps.supportedLevels),
            })
            .withSetter(EncProfileLevelSetter)
            .build());

    const uint64_t encInUsage = ComputeInitialEncInputUsage(mDesc.codecType, mDesc.isSecure);
    OPENC2_DEBUG("[%s] Encoder input usage=0x%llx (ubwcUsage=%d linearMask=0x%x)",
          mDesc.c2Name.c_str(), static_cast<unsigned long long>(encInUsage),
          ShouldAdvertise8BitInputUbwc() ? 1 : 0,
          OpenC2VendorXML::Get().encLinearColorFormat());
    auto* encUsageSetter =
        (mDesc.codecType == CodecType::HEIC)
            ? (mDesc.isSecure ? EncInputUsageSetter<false, true, true>
                              : EncInputUsageSetter<false, true, false>)
            : ((mDesc.codecType == CodecType::HEVC)
                   ? (mDesc.isSecure ? EncInputUsageSetter<true, false, true>
                                     : EncInputUsageSetter<true, false, false>)
                   : (mDesc.isSecure ? EncInputUsageSetter<false, false, true>
                                     : EncInputUsageSetter<false, false, false>));
    addParameter(
        DefineParam(mInputUsage, C2_PARAMKEY_INPUT_STREAM_USAGE)
            .withDefault(new C2StreamUsageTuning::input(0u, encInUsage))
            .withFields({C2F(mInputUsage, value).any()})
            .withSetter(encUsageSetter, mEncProfileLevel)
            .build());

    addParameter(
        DefineParam(mInputDataSpace, C2_PARAMKEY_DATA_SPACE)
            .withDefault(new C2StreamDataSpaceInfo::input(0u, 0u))
            .withFields({C2F(mInputDataSpace, value).any()})
            .withSetter(Setter<decltype(*mInputDataSpace)>::NonStrictValueWithNoDeps)
            .build());

    addParameter(
        DefineParam(mRotation, C2_PARAMKEY_ROTATION)
            .withDefault(new C2StreamRotationInfo::input(0u, 0))
            .withFields({C2F(mRotation, value).oneOf(
                    {0, OpenC2C2d::kRotate90, OpenC2C2d::kRotate180, OpenC2C2d::kRotate270})})
            .withSetter(Setter<decltype(*mRotation)>::NonStrictValueWithNoDeps)
            .build());

    addParameter(
        DefineParam(mEncCrop, C2_PARAMKEY_CROP_RECT)
            .withDefault(new C2StreamCropRectInfo::input(0u, C2Rect(1280, 720)))
            .withFields({
                C2F(mEncCrop, width).inRange(0, mDesc.maxWidth),
                C2F(mEncCrop, height).inRange(0, mDesc.maxHeight),
                C2F(mEncCrop, left).inRange(0, mDesc.maxWidth),
                C2F(mEncCrop, top).inRange(0, mDesc.maxHeight),
            })
            .withSetter(EncCropSetter, mEncSize)
            .build());

    mGop = C2StreamGopTuning::output::AllocShared(0u, 0u);
    addParameter(
        DefineParam(mGop, C2_PARAMKEY_GOP)
            .withDefault(mGop)
            .withFields({C2F(mGop, m.values[0].type_).any(),
                         C2F(mGop, m.values[0].count).any()})
            .withSetter(Setter<C2StreamGopTuning::output>::NonStrictValuesWithNoDeps)
            .build());

    mLayering = C2StreamTemporalLayeringTuning::output::AllocShared(0u, 0u, 0u, 0u);
    addParameter(
        DefineParam(mLayering, C2_PARAMKEY_TEMPORAL_LAYERING)
            .withDefault(mLayering)
            .withFields({
                C2F(mLayering, m.layerCount).inRange(0u, maxHierLayers),
                C2F(mLayering, m.bLayerCount).inRange(0u, hwCaps.maxHierBLayers),
                C2F(mLayering, m.bitrateRatios).inRange(0.0f, 1.0f),
            })
            .withSetter(TemporalLayeringSetter)
            .build());

    mQp = C2StreamPictureQuantizationTuning::output::AllocShared(0u, 0u);
    addParameter(
        DefineParam(mQp, C2_PARAMKEY_PICTURE_QUANTIZATION)
            .withDefault(mQp)
            .withFields({
                C2F(mQp, m.values[0].type_).any(),
                C2F(mQp, m.values[0].min).inRange(minQpBound, maxQpBound),
                C2F(mQp, m.values[0].max).inRange(minQpBound, maxQpBound),
            })
            .withSetter(Setter<C2StreamPictureQuantizationTuning::output>::NonStrictValuesWithNoDeps)
            .build());

    addParameter(
        DefineParam(mEncHdrStatic, C2_PARAMKEY_HDR_STATIC_INFO)
            .withDefault(new C2StreamHdrStaticInfo::input(0u))
            .withFields({
                C2F(mEncHdrStatic, mastering.red.x).any(),
                C2F(mEncHdrStatic, mastering.red.y).any(),
                C2F(mEncHdrStatic, mastering.green.x).any(),
                C2F(mEncHdrStatic, mastering.green.y).any(),
                C2F(mEncHdrStatic, mastering.blue.x).any(),
                C2F(mEncHdrStatic, mastering.blue.y).any(),
                C2F(mEncHdrStatic, mastering.white.x).any(),
                C2F(mEncHdrStatic, mastering.white.y).any(),
                C2F(mEncHdrStatic, mastering.maxLuminance).any(),
                C2F(mEncHdrStatic, mastering.minLuminance).any(),
                C2F(mEncHdrStatic, maxCll).any(),
                C2F(mEncHdrStatic, maxFall).any(),
            })
            .withSetter(Setter<decltype(*mEncHdrStatic)>::NonStrictValuesWithNoDeps)
            .build());

    if (mDesc.codecType == CodecType::HEVC) {
        addParameter(
            DefineParam(mEncHdr10Plus, C2_PARAMKEY_INPUT_HDR10_PLUS_INFO)
                .withDefault(C2StreamHdr10PlusInfo::input::AllocShared(0, 0u))
                .withFields({C2F(mEncHdr10Plus, m.value).any()})
                .withSetter(Setter<decltype(*mEncHdr10Plus)>::NonStrictValuesWithNoDeps)
                .build());

        auto defEncHdrDyn = C2StreamHdrDynamicMetadataInfo::input::AllocShared(
            0, 0u, C2Config::HDR_DYNAMIC_METADATA_TYPE_SMPTE_2094_40);
        addParameter(
            DefineParam(mEncHdrDynamic, C2_PARAMKEY_INPUT_HDR_DYNAMIC_INFO)
                .withDefault(defEncHdrDyn)
                .withFields({
                    C2F(mEncHdrDynamic, m.type_).oneOf({
                        C2Config::HDR_DYNAMIC_METADATA_TYPE_SMPTE_2094_40,
                    }),
                    C2F(mEncHdrDynamic, m.data).any(),
                })
                .withSetter(Setter<decltype(*mEncHdrDynamic)>::NonStrictValuesWithNoDeps)
                .build());
    }

    addParameter(
        DefineParam(mEncPixelAspectRatio, C2_PARAMKEY_PIXEL_ASPECT_RATIO)
            .withDefault(new C2StreamPixelAspectRatioInfo::input(0u, 1u, 1u))
            .withFields({
                C2F(mEncPixelAspectRatio, width).greaterThan(0u),
                C2F(mEncPixelAspectRatio, height).greaterThan(0u),
            })
            .withSetter(Setter<decltype(*mEncPixelAspectRatio)>::NonStrictValuesWithNoDeps)
            .build());

    addParameter(
        DefineParam(mEncSliceSpacing, "qti-ext-enc-slice")
            .withDefault(new C2QtiEncSliceSpacingTuning(0))
            .withFields({C2F(mEncSliceSpacing, spacing).inRange(0, static_cast<int32_t>(hwCaps.maxSliceMB))})
            .withSetter(Setter<decltype(*mEncSliceSpacing)>::NonStrictValueWithNoDeps)
            .build());

    addParameter(
        DefineParam(mEncErrorCorrection, "qti-ext-enc-error-correction")
            .withDefault(new C2QtiEncErrorCorrectionTuning(0))
            .withFields({C2F(mEncErrorCorrection, resyncMarkerSpacingBits).inRange(
                    0, static_cast<int32_t>(std::min(hwCaps.maxSliceBytes, uint32_t{INT32_MAX / 8}) * 8))})
            .withSetter(Setter<decltype(*mEncErrorCorrection)>::NonStrictValueWithNoDeps)
            .build());

    const int32_t maxLtr = static_cast<int32_t>(hwCaps.maxLtrCount);
    const bool vp8Ltr = mDesc.codecType == CodecType::VP8;
    const int32_t maxMark = vp8Ltr ? (maxLtr > 0 ? maxLtr - 1 : -1) : maxLtr;
    const int32_t maxUse = vp8Ltr ? (maxLtr > 0 ? (1 << maxLtr) - 1 : -1) : maxLtr;
    addParameter(
        DefineParam(mEncCapsLtr, "qti-ext-enc-caps-ltr")
            .withConstValue(new C2QtiEncCapsLtrInfo(maxLtr))
            .build());

    addParameter(
        DefineParam(mPrependHeader, C2_PARAMKEY_PREPEND_HEADER_MODE)
            .withDefault(new C2PrependHeaderModeSetting(C2Config::PREPEND_HEADER_TO_ALL_SYNC))
            .withFields({C2F(mPrependHeader, value).oneOf({
                C2Config::PREPEND_HEADER_TO_NONE,
                C2Config::PREPEND_HEADER_ON_CHANGE,
                C2Config::PREPEND_HEADER_TO_ALL_SYNC,
            })})
            .withSetter(Setter<decltype(*mPrependHeader)>::NonStrictValueWithNoDeps)
            .build());

    addParameter(
        DefineParam(mComplexity, C2_PARAMKEY_COMPLEXITY)
            .withDefault(new C2StreamComplexityTuning::output(0u, 100u))
            .withFields({C2F(mComplexity, value).inRange(0u, 100u)})
            .withSetter(Setter<decltype(*mComplexity)>::NonStrictValueWithNoDeps)
            .build());

    if (mDesc.codecType == CodecType::HEIC) {
        auto defaultTile = new C2StreamTileLayoutInfo::output(0u);
        defaultTile->tile = C2PictureSizeStruct(512u, 512u);
        defaultTile->columnCount = 1u;
        defaultTile->rowCount = 1u;
        addParameter(
            DefineParam(mTileLayout, C2_PARAMKEY_TILE_LAYOUT)
                .withDefault(defaultTile)
                .withFields({
                    C2F(mTileLayout, tile.width).inRange(512u, 512u),
                    C2F(mTileLayout, tile.height).inRange(512u, 512u),
                    C2F(mTileLayout, columnCount).inRange(1u, 16u),
                    C2F(mTileLayout, rowCount).inRange(1u, 16u),
                    C2F(mTileLayout, order).any(),
                })
                .withSetter(Setter<decltype(*mTileLayout)>::NonStrictValuesWithNoDeps)
                .build());
    }

    addParameter(
        DefineParam(mLogStatsDelay, "vendor.qc2.log.stats.delay")
            .withDefault(new C2QtiLogStatsDelayTuning(0))
            .withFields({C2F(mLogStatsDelay, value).inRange(0, 60000)})
            .withSetter(Setter<decltype(*mLogStatsDelay)>::NonStrictValueWithNoDeps)
            .build());

    addParameter(
        DefineParam(mEncBitrateModeExt, "qti-ext-enc-bitrate-mode")
            .withDefault(new C2QtiEncBitrateModeExtTuning(0))
            .withFields({C2F(mEncBitrateModeExt, value).any()})
            .withSetter(Setter<decltype(*mEncBitrateModeExt)>::NonStrictValueWithNoDeps)
            .build());

    addParameter(
        DefineParam(mEncEntropyMode, "qti-ext-enc-entropy-mode")
            .withDefault(new C2QtiEncEntropyModeTuning(-1))
            .withFields({C2F(mEncEntropyMode, value).inRange(-1, 1)})
            .withSetter(Setter<decltype(*mEncEntropyMode)>::NonStrictValueWithNoDeps)
            .build());

    addParameter(
        DefineParam(mEncInitQp, "qti-ext-enc-initial-qp")
            .withDefault(new C2QtiEncInitQpTuning(0, 0, 0, 0, 0, 0))
            .withFields({
                C2F(mEncInitQp, qpI).inRange(minQpBound, maxQpBound),
                C2F(mEncInitQp, qpP).inRange(minQpBound, maxQpBound),
                C2F(mEncInitQp, qpB).inRange(minQpBound, maxQpBound),
                C2F(mEncInitQp, qpIEnable).inRange(0, 1),
                C2F(mEncInitQp, qpPEnable).inRange(0, 1),
                C2F(mEncInitQp, qpBEnable).inRange(0, 1),
            })
            .withSetter(Setter<decltype(*mEncInitQp)>::NonStrictValuesWithNoDeps)
            .build());

    addParameter(
        DefineParam(mEncCapsVtDriverVersion, "qti-ext-enc-caps-vt-driver-version")
            .withConstValue(new C2QtiEncCapsVtDriverVersionInfo(65536))
            .build());

    addParameter(
        DefineParam(mEncCapsPreproc, "qti-ext-enc-caps-preprocess")
            .withConstValue(new C2QtiEncCapsPreprocInfo(/*maxDownscaleFactor=*/1, /*rotation=*/1))
            .build());

    addParameter(
        DefineParam(mEncCapsTemporalLayers, "qti-ext-enc-caps-temporal-layers")
            .withConstValue(new C2QtiEncCapsTemporalLayersInfo(
                static_cast<int32_t>(hwCaps.maxHierPLayers), static_cast<int32_t>(hwCaps.maxHierBLayers)))
            .build());

    // Lahaina / Kona extended encoder vendor parameters
    addParameter(
        DefineParam(mEncMirror, "qti-ext-enc-preprocess-mirror")
            .withDefault(new C2QtiEncMirrorTuning(0))
            .withFields({C2F(mEncMirror, value).inRange(0, 3)})
            .withSetter(Setter<decltype(*mEncMirror)>::NonStrictValueWithNoDeps)
            .build());
    addParameter(
        DefineParam(mEncCvpMetadata, "qti-ext-enc-info-metadata-cvp")
            .withDefault(new C2QtiEncCvpMetadataTuning(0))
            .withFields({C2F(mEncCvpMetadata, value).any()})
            .withSetter(Setter<decltype(*mEncCvpMetadata)>::NonStrictValueWithNoDeps)
            .build());
    addParameter(
        DefineParam(mEncCvpSkipRatio, "qti-ext-enc-cvp-skipratio")
            .withDefault(new C2QtiEncCvpSkipRatioTuning(0))
            .withFields({C2F(mEncCvpSkipRatio, value).inRange(0, 100)})
            .withSetter(Setter<decltype(*mEncCvpSkipRatio)>::NonStrictValueWithNoDeps)
            .build());
    addParameter(
        DefineParam(mEncUbwcStats, "qti-ext-enc-info-ubwc_stats")
            .withDefault(new C2QtiEncUbwcStatsInfo(0))
            .withFields({C2F(mEncUbwcStats, value).any()})
            .withSetter(Setter<decltype(*mEncUbwcStats)>::NonStrictValueWithNoDeps)
            .build());
    addParameter(
        DefineParam(mEncMisrInfo, "qti-ext-enc-misr-info")
            .withDefault(new C2QtiEncMisrInfo(0))
            .withFields({C2F(mEncMisrInfo, value).any()})
            .withSetter(Setter<decltype(*mEncMisrInfo)>::NonStrictValueWithNoDeps)
            .build());
    addParameter(
        DefineParam(mEncBlurInfo, "qti-ext-enc-blurinfo")
            .withDefault(new C2QtiEncBlurInfoTuning(0))
            .withFields({C2F(mEncBlurInfo, value).inRange(0, INT32_MAX)})
            .withSetter(Setter<decltype(*mEncBlurInfo)>::NonStrictValueWithNoDeps)
            .build());
    addParameter(
        DefineParam(mEncSuperFrame, "qti-ext-enc-super-frame")
            .withDefault(new C2QtiEncSuperFrameTuning(0))
            .withFields({C2F(mEncSuperFrame, value).inRange(0, 32)})
            .withSetter(Setter<decltype(*mEncSuperFrame)>::NonStrictValueWithNoDeps)
            .build());
    addParameter(
        DefineParam(mEncBitrateBoost, "qti-ext-enc-bitrate-boost-margin")
            .withDefault(new C2QtiEncBitrateBoostTuning(-1))
            .withFields({C2F(mEncBitrateBoost, value).inRange(-1, 100)})
            .withSetter(Setter<decltype(*mEncBitrateBoost)>::NonStrictValueWithNoDeps)
            .build());
    addParameter(
        DefineParam(mEncNativeRecording, "qti-ext-enc-info-native_recording")
            .withDefault(new C2QtiEncNativeRecordingTuning(0))
            .withFields({C2F(mEncNativeRecording, value).inRange(0, 1)})
            .withSetter(Setter<decltype(*mEncNativeRecording)>::NonStrictValueWithNoDeps)
            .build());
    addParameter(
        DefineParam(mEncAvTimerTimestamps, "qti-ext-enc-timestamp-source-avtimer")
            .withDefault(new C2QtiEncAvTimerTimestampsTuning(0))
            .withFields({C2F(mEncAvTimerTimestamps, value).inRange(0, 1)})
            .withSetter(Setter<decltype(*mEncAvTimerTimestamps)>::NonStrictValueWithNoDeps)
            .build());
    addParameter(
        DefineParam(mEncVbvDelay, "qti-ext-enc-vbvdelay")
            .withDefault(new C2QtiEncVbvDelayTuning(0))
            .withFields({C2F(mEncVbvDelay, value).inRange(0, 1000)})
            .withSetter(Setter<decltype(*mEncVbvDelay)>::NonStrictValueWithNoDeps)
            .build());
    addParameter(
        DefineParam(mEncBaseLayerPid, "qti-ext-enc-base-layer-pid")
            .withDefault(new C2QtiEncBaseLayerPidTuning(0))
            .withFields({C2F(mEncBaseLayerPid, value).any()})
            .withSetter(Setter<decltype(*mEncBaseLayerPid)>::NonStrictValueWithNoDeps)
            .build());
    addParameter(
        DefineParam(mEncRoiInfo, "qti-ext-enc-roiinfo")
            .withDefault(new C2QtiEncRoiInfoTuning(0))
            .withFields({C2F(mEncRoiInfo, value).any()})
            .withSetter(Setter<decltype(*mEncRoiInfo)>::NonStrictValueWithNoDeps)
            .build());
    addParameter(
        DefineParam(mEncChromaQpOffset, "qti-ext-enc-chroma-qp-offset")
            .withDefault(new C2QtiEncChromaQpOffsetTuning(INT32_MAX))
            .withFields({C2F(mEncChromaQpOffset, value).oneOf({-12, 0, INT32_MAX})})
            .withSetter(Setter<decltype(*mEncChromaQpOffset)>::NonStrictValueWithNoDeps)
            .build());
    addParameter(
        DefineParam(mEncDynamicFrameRate, "qti-ext-enc-dynamic-frame-rate")
            .withDefault(new C2QtiEncDynamicFrameRateTuning(0.0f))
            .withFields({C2F(mEncDynamicFrameRate, value).inRange(0.0f, static_cast<float>(mDesc.maxFrameRate))})
            .withSetter(Setter<decltype(*mEncDynamicFrameRate)>::NonStrictValueWithNoDeps)
            .build());
    addParameter(
        DefineParam(mEncFrameQp, "qti-ext-enc-frame-qp")
            .withDefault(new C2QtiEncFrameQpInfo(0))
            .withFields({C2F(mEncFrameQp, value).inRange(minQpBound, maxQpBound)})
            .withSetter(Setter<decltype(*mEncFrameQp)>::NonStrictValueWithNoDeps)
            .build());
    addParameter(
        DefineParam(mEncVp8RefFrame, "qti-ext-enc-vp8-refframe")
            .withDefault(new C2QtiEncVp8RefFrameTuning(0))
            .withFields({C2F(mEncVp8RefFrame, value).inRange(0, 1)})
            .withSetter(Setter<decltype(*mEncVp8RefFrame)>::NonStrictValueWithNoDeps)
            .build());

    addParameter(
        DefineParam(mEncLtrCount, "qti-ext-enc-ltr-count")
            .withDefault(new C2QtiEncLtrCountTuning(0))
            .withFields({C2F(mEncLtrCount, numLtrFrames).inRange(0, std::max<int32_t>(0, maxLtr))})
            .withSetter(Setter<decltype(*mEncLtrCount)>::NonStrictValueWithNoDeps)
            .build());

    addParameter(
        DefineParam(mEncLtr, "qti-ext-enc-ltr")
            .withDefault(new C2QtiEncLtrTuning(-1, -1))
            .withFields({
                C2F(mEncLtr, markFrame).inRange(-1, maxMark),
                C2F(mEncLtr, useFrame).inRange(-1, maxUse),
            })
            .withSetter(Setter<decltype(*mEncLtr)>::NonStrictValuesWithNoDeps)
            .build());
}

uint32_t OpenC2Interface::getWidth() const {
    auto lk = lock();
    return mDecSize ? mDecSize->width : (mEncSize ? mEncSize->width : 1280u);
}

uint32_t OpenC2Interface::getHeight() const {
    auto lk = lock();
    return mDecSize ? mDecSize->height : (mEncSize ? mEncSize->height : 720u);
}

uint32_t OpenC2Interface::getPixelFormat() const {
    auto lk = lock();
    if (mDesc.kind == C2Component::KIND_DECODER) {
        return mDecPixelFormat ? mDecPixelFormat->value : PixFmt::HAL_YCBCR_420_888;
    }
    return mDesc.kind == C2Component::KIND_ENCODER && mEncPixelFormat ? mEncPixelFormat->value : PixFmt::HAL_YCBCR_420_888;
}

uint32_t OpenC2Interface::getBitrate() const {
    auto lk = lock();
    return std::clamp(mBitrate ? mBitrate->value : 4000000u, 1u, mDesc.maxBitrate);
}

uint32_t OpenC2Interface::getBitrateMode() const {
    auto lk = lock();
    return mBitrateMode ? static_cast<uint32_t>(mBitrateMode->value)
                        : static_cast<uint32_t>(C2Config::BITRATE_VARIABLE);
}

float OpenC2Interface::getFrameRate() const {
    auto lk = lock();
    float fps = mDecFrameRate ? mDecFrameRate->value
                              : (mEncFrameRate ? mEncFrameRate->value : 30.0f);
    return std::isfinite(fps) && fps > 0.0f
            ? std::min(fps, static_cast<float>(mDesc.maxFrameRate)) : 30.0f;
}

uint32_t OpenC2Interface::getSyncFramePeriodFrames() const {
    auto lk = lock();
    if (!mSyncFramePeriod) {
        return 0;
    }
    if (mSyncFramePeriod->value < 0) {
        return UINT32_MAX;  // Infinite GOP (single initial IDR, no periodic I-frames)
    }
    if (mSyncFramePeriod->value == 0) {
        return 1;
    }
    const float configuredFps = mEncFrameRate
            ? std::min(mEncFrameRate->value, static_cast<float>(mDesc.maxFrameRate)) : 30.0f;
    const double fps = std::isfinite(configuredFps) && configuredFps > 0.0f ? configuredFps : 30.0;
    const double frames = std::round(mSyncFramePeriod->value / 1000000.0 * fps);
    return static_cast<uint32_t>(std::clamp(frames, 1.0,
        static_cast<double>(std::numeric_limits<int32_t>::max())));
}

uint32_t OpenC2Interface::getProfile() const {
    auto lk = lock();
    if (mDecProfileLevel) return static_cast<uint32_t>(mDecProfileLevel->profile);
    if (mEncProfileLevel) return static_cast<uint32_t>(mEncProfileLevel->profile);
    return 0;
}

uint32_t OpenC2Interface::getLevel() const {
    auto lk = lock();
    if (mDecProfileLevel) return static_cast<uint32_t>(mDecProfileLevel->level);
    if (mEncProfileLevel) return static_cast<uint32_t>(mEncProfileLevel->level);
    return 0;
}

bool OpenC2Interface::preferCyclicIntraRefresh() const {
    auto lk = lock();
    return mEncIntraRefreshType && mEncIntraRefreshType->value == 1;
}

float OpenC2Interface::getIntraRefreshPeriod() const {
    auto lk = lock();
    return mIntraRefresh ? mIntraRefresh->period : 0.0f;
}

void OpenC2Interface::updateIntraRefreshPeriod(uint32_t frames) {
    auto lk = lock();
    if (mIntraRefresh) {
        mIntraRefresh->mode = frames ? C2Config::INTRA_REFRESH_ARBITRARY
                                     : C2Config::INTRA_REFRESH_DISABLED;
        mIntraRefresh->period = static_cast<float>(frames);
    }
}

bool OpenC2Interface::getLowLatency() const {
    auto lk = lock();
    return mLowLatency ? (mLowLatency->value != 0) : mDesc.isLowLatency;
}

bool OpenC2Interface::getSyncFrameRequestAndClear() {
    auto lk = lock();
    if (!mRequestSync || !mRequestSync->value) {
        return false;
    }
    mRequestSync->value = C2_FALSE;
    return true;
}

C2BlockPool::local_id_t OpenC2Interface::getOutputPoolId() const {
    auto lk = lock();
    if (mOutputBlockPools && mOutputBlockPools->flexCount() > 0) {
        return mOutputBlockPools->m.values[0];
    }
    return (mDesc.kind == C2Component::KIND_DECODER)
               ? C2BlockPool::BASIC_GRAPHIC
               : C2BlockPool::BASIC_LINEAR;
}

uint32_t OpenC2Interface::getOutputDelay() const {
    auto lk = lock();
    return mActualOutputDelay ? mActualOutputDelay->value : 8u;
}

uint32_t OpenC2Interface::getInputMaxBufSize() const {
    auto lk = lock();
    return mInputMaxBufSize ? mInputMaxBufSize->value : 4423680u;
}

uint64_t OpenC2Interface::getInputUsage() const {
    auto lk = lock();
    return mInputUsage ? mInputUsage->value : 0u;
}

uint64_t OpenC2Interface::getOutputUsage() const {
    auto lk = lock();
    return mOutputUsage ? mOutputUsage->value : 0u;
}

int32_t OpenC2Interface::getEncMirror() const {
    auto lk = lock();
    return mEncMirror ? mEncMirror->value : 0;
}

int32_t OpenC2Interface::getEncNativeRecording() const {
    auto lk = lock();
    return mEncNativeRecording ? mEncNativeRecording->value : 0;
}

int32_t OpenC2Interface::getEncBitrateBoost() const {
    auto lk = lock();
    return mEncBitrateBoost ? mEncBitrateBoost->value : -1;
}

int32_t OpenC2Interface::getEncChromaQpOffset() const {
    auto lk = lock();
    return mEncChromaQpOffset ? mEncChromaQpOffset->value : INT32_MAX;
}

int32_t OpenC2Interface::getEncBlur() const {
    auto lk = lock();
    return mEncBlurInfo ? mEncBlurInfo->value : 0;
}

int32_t OpenC2Interface::getEncSuperFrame() const {
    auto lk = lock();
    return mEncSuperFrame ? mEncSuperFrame->value : 0;
}

int32_t OpenC2Interface::getEncCvpMetadata() const {
    auto lk = lock();
    return mEncCvpMetadata ? mEncCvpMetadata->value : 0;
}

int32_t OpenC2Interface::getEncCvpSkipRatio() const {
    auto lk = lock();
    return mEncCvpSkipRatio ? mEncCvpSkipRatio->value : 0;
}

int32_t OpenC2Interface::getEncRoiInfo() const {
    auto lk = lock();
    return mEncRoiInfo ? mEncRoiInfo->value : 0;
}

uint32_t OpenC2Interface::getComplexity() const {
    auto lk = lock();
    return mComplexity ? mComplexity->value : 100u;
}

float OpenC2Interface::getEncDynamicFrameRate() const {
    auto lk = lock();
    return mEncDynamicFrameRate
            ? std::min(mEncDynamicFrameRate->value, static_cast<float>(mDesc.maxFrameRate)) : 0.0f;
}

uint32_t OpenC2Interface::getQuality() const {
    auto lk = lock();
    return mQuality ? mQuality->value : 80u;
}

float OpenC2Interface::getOperatingRate() const {
    auto lk = lock();
    return mOperatingRate ? mOperatingRate->value : 30.0f;
}

int32_t OpenC2Interface::getPriority() const {
    auto lk = lock();
    return mPriority ? mPriority->value : 1;
}

int32_t OpenC2Interface::getRotation() const {
    auto lk = lock();
    return mRotation ? mRotation->value : 0;
}

uint32_t OpenC2Interface::getBFrames() const {
    auto lk = lock();
    if (!mGop) return 0u;
    for (size_t i = 0; i < mGop->flexCount(); ++i) {
        if ((mGop->m.values[i].type_ & C2Config::B_FRAME) != 0) {
            return mGop->m.values[i].count;
        }
    }
    return 0u;
}

uint32_t OpenC2Interface::getTemporalLayerCount() const {
    auto lk = lock();
    return mLayering ? mLayering->m.layerCount : 0u;
}

uint32_t OpenC2Interface::getTemporalBLayerCount() const {
    auto lk = lock();
    return mLayering ? mLayering->m.bLayerCount : 0u;
}

std::vector<float> OpenC2Interface::getTemporalLayerBitrateRatios() const {
    auto lk = lock();
    std::vector<float> ratios;
    if (!mLayering) return ratios;
    const size_t n = mLayering->flexCount();
    ratios.reserve(n);
    for (size_t i = 0; i < n; ++i) {
        ratios.push_back(mLayering->m.bitrateRatios[i]);
    }
    return ratios;
}

void OpenC2Interface::getTileLayout(uint32_t* tileW, uint32_t* tileH,
                                    uint32_t* cols, uint32_t* rows) const {
    auto lk = lock();
    const uint32_t w = (mTileLayout && mTileLayout->tile.width > 0) ? mTileLayout->tile.width : 512u;
    const uint32_t h = (mTileLayout && mTileLayout->tile.height > 0) ? mTileLayout->tile.height : 512u;
    if (tileW) *tileW = w;
    if (tileH) *tileH = h;
    if (cols) *cols = (mTileLayout && mTileLayout->columnCount > 0) ? mTileLayout->columnCount : 1u;
    if (rows) *rows = (mTileLayout && mTileLayout->rowCount > 0) ? mTileLayout->rowCount : 1u;
}

bool OpenC2Interface::getPixelAspectRatio(uint32_t* width, uint32_t* height) const {
    auto lk = lock();
    if (!mEncPixelAspectRatio ||
        mEncPixelAspectRatio->width == 0 || mEncPixelAspectRatio->height == 0 ||
        (mEncPixelAspectRatio->width == 1 && mEncPixelAspectRatio->height == 1)) {
        return false;
    }
    if (width) *width = mEncPixelAspectRatio->width;
    if (height) *height = mEncPixelAspectRatio->height;
    return true;
}

bool OpenC2Interface::getThumbnailMode() const {
    auto lk = lock();
    return mDecThumbnailMode && (mDecThumbnailMode->value != 0);
}

bool OpenC2Interface::getDecodeOrder() const {
    auto lk = lock();
    return mDecPictureOrder && (mDecPictureOrder->enable != 0);
}

bool OpenC2Interface::getDecForceNonUbwc() const {
    auto lk = lock();
    return mDecForceNonUbwc && (mDecForceNonUbwc->value != 0);
}

bool OpenC2Interface::getDecHeifMode() const {
    auto lk = lock();
    return mDecHeifMode && (mDecHeifMode->value != 0);
}

bool OpenC2Interface::getDecDropCorrupt() const {
    auto lk = lock();
    return mDecDropCorrupt && (mDecDropCorrupt->value != 0);
}

float OpenC2Interface::getDecRenderFrameRate() const {
    auto lk = lock();
    return mDecRenderFrameRate ? mDecRenderFrameRate->value : 0.0f;
}

bool OpenC2Interface::getDecLengthPrefixedNal() const {
    auto lk = lock();
    return mDecNalLength && mDecNalLength->value == 4;
}

bool OpenC2Interface::getDecTimestampReorder() const {
    auto lk = lock();
    return mDecTimestampReorder && (mDecTimestampReorder->value != 0);
}

uint32_t OpenC2Interface::getPrependHeaderMode() const {
    auto lk = lock();
    return mPrependHeader ? static_cast<uint32_t>(mPrependHeader->value)
                          : static_cast<uint32_t>(C2Config::PREPEND_HEADER_TO_ALL_SYNC);
}

int32_t OpenC2Interface::getEncBitrateModeExt() const {
    auto lk = lock();
    return mEncBitrateModeExt ? mEncBitrateModeExt->value : 0;
}

bool OpenC2Interface::getEncHdr10PlusInput(std::vector<uint8_t>* out) const {
    if (!out) return false;
    auto lk = lock();
    if (mEncHdr10Plus && mEncHdr10Plus->flexCount() > 0) {
        out->assign(mEncHdr10Plus->m.value, mEncHdr10Plus->m.value + mEncHdr10Plus->flexCount());
        return true;
    }
    if (mEncHdrDynamic && mEncHdrDynamic->flexCount() > 0 &&
        mEncHdrDynamic->m.type_ == C2Config::HDR_DYNAMIC_METADATA_TYPE_SMPTE_2094_40) {
        out->assign(mEncHdrDynamic->m.data, mEncHdrDynamic->m.data + mEncHdrDynamic->flexCount());
        return true;
    }
    return false;
}

int32_t OpenC2Interface::getEncVbvDelay() const {
    auto lk = lock();
    return mEncVbvDelay ? mEncVbvDelay->value : 0;
}

int32_t OpenC2Interface::getEncBaseLayerPid() const {
    auto lk = lock();
    return mEncBaseLayerPid ? mEncBaseLayerPid->value : 0;
}

int32_t OpenC2Interface::getLogStatsDelayMs() const {
    auto lk = lock();
    return mLogStatsDelay ? mLogStatsDelay->value : 0;
}

int32_t OpenC2Interface::getEncEntropyMode() const {
    auto lk = lock();
    return mEncEntropyMode ? mEncEntropyMode->value : -1;
}

bool OpenC2Interface::getEncInitQp(int32_t* qpI, int32_t* qpP, int32_t* qpB,
                                   bool* enI, bool* enP, bool* enB) const {
    auto lk = lock();
    if (!mEncInitQp) return false;
    const bool ei = (mEncInitQp->qpIEnable != 0);
    const bool ep = (mEncInitQp->qpPEnable != 0);
    const bool eb = (mEncInitQp->qpBEnable != 0);
    if (!ei && !ep && !eb) return false;
    if (qpI) *qpI = mEncInitQp->qpI;
    if (qpP) *qpP = mEncInitQp->qpP;
    if (qpB) *qpB = mEncInitQp->qpB;
    if (enI) *enI = ei;
    if (enP) *enP = ep;
    if (enB) *enB = eb;
    return true;
}

uint32_t OpenC2Interface::getSliceSpacingMb() const {
    auto lk = lock();
    return (mEncSliceSpacing && mEncSliceSpacing->spacing > 0)
               ? static_cast<uint32_t>(mEncSliceSpacing->spacing)
               : 0u;
}

uint32_t OpenC2Interface::getSliceSpacingBytes() const {
    auto lk = lock();
    if (!mEncErrorCorrection || mEncErrorCorrection->resyncMarkerSpacingBits <= 0) {
        return 0u;
    }
    return (static_cast<uint32_t>(mEncErrorCorrection->resyncMarkerSpacingBits) + 7u) / 8u;
}

uint32_t OpenC2Interface::getLtrCount() const {
    auto lk = lock();
    return (mEncLtrCount && mEncLtrCount->numLtrFrames > 0)
               ? static_cast<uint32_t>(mEncLtrCount->numLtrFrames)
               : 0u;
}

bool OpenC2Interface::getLtrMarkFrameAndClear(int32_t* outIdx) {
    auto lk = lock();
    if (!mEncLtr || mEncLtr->markFrame < 0) return false;
    if (outIdx) *outIdx = mEncLtr->markFrame;
    mEncLtr->markFrame = -1;
    return true;
}

bool OpenC2Interface::getLtrUseFrameAndClear(int32_t* outIdx) {
    auto lk = lock();
    if (!mEncLtr || mEncLtr->useFrame < 0) return false;
    if (outIdx) *outIdx = mEncLtr->useFrame;
    mEncLtr->useFrame = -1;
    return true;
}

bool OpenC2Interface::getInputCrop(uint32_t* left, uint32_t* top,
                                  uint32_t* width, uint32_t* height) const {
    auto lk = lock();
    if (!mEncCrop || mEncCrop->width == 0 || mEncCrop->height == 0) {
        return false;
    }
    if (left) *left = mEncCrop->left;
    if (top) *top = mEncCrop->top;
    if (width) *width = mEncCrop->width;
    if (height) *height = mEncCrop->height;
    return true;
}

bool OpenC2Interface::getHdrStaticInput(C2HdrStaticMetadataStruct* out) const {
    auto lk = lock();
    if (!mEncHdrStatic || !out) return false;
    if (mEncHdrStatic->mastering.maxLuminance <= 0.0f &&
        mEncHdrStatic->maxCll <= 0.0f && mEncHdrStatic->maxFall <= 0.0f) {
        return false;
    }
    out->mastering = mEncHdrStatic->mastering;
    out->maxCll = mEncHdrStatic->maxCll;
    out->maxFall = mEncHdrStatic->maxFall;
    return true;
}

bool OpenC2Interface::getHdrStaticOutput(C2HdrStaticMetadataStruct* out) const {
    auto lk = lock();
    if (!mDecHdrStatic || !out) return false;
    if (mDecHdrStatic->mastering.maxLuminance <= 0.0f &&
        mDecHdrStatic->maxCll <= 0.0f && mDecHdrStatic->maxFall <= 0.0f) {
        return false;
    }
    out->mastering = mDecHdrStatic->mastering;
    out->maxCll = mDecHdrStatic->maxCll;
    out->maxFall = mDecHdrStatic->maxFall;
    return true;
}

bool OpenC2Interface::getQpRange(int32_t* minQp, int32_t* maxQp) const {
    auto lk = lock();
    if (!mQp || mQp->flexCount() == 0) return false;
    int32_t lo = INT32_MAX, hi = 0;
    for (size_t i = 0; i < mQp->flexCount(); ++i) {
        lo = std::min(lo, mQp->m.values[i].min);
        hi = std::max(hi, mQp->m.values[i].max);
    }
    if (lo > hi) return false;
    if (minQp) *minQp = lo;
    if (maxQp) *maxQp = hi;
    return true;
}

bool OpenC2Interface::getQpBounds(int32_t* minI, int32_t* maxI,
                                  int32_t* minP, int32_t* maxP,
                                  int32_t* minB, int32_t* maxB) const {
    auto lk = lock();
    if (!mQp || mQp->flexCount() == 0) return false;
    int32_t loI = INT32_MAX, hiI = 0;
    int32_t loP = INT32_MAX, hiP = 0;
    int32_t loB = INT32_MAX, hiB = 0;
    bool hasI = false, hasP = false, hasB = false;
    for (size_t i = 0; i < mQp->flexCount(); ++i) {
        const auto& v = mQp->m.values[i];
        if (v.type_ == C2Config::I_FRAME) {
            loI = std::min(loI, v.min); hiI = std::max(hiI, v.max); hasI = true;
        } else if (v.type_ == C2Config::P_FRAME) {
            loP = std::min(loP, v.min); hiP = std::max(hiP, v.max); hasP = true;
        } else if (v.type_ == C2Config::B_FRAME) {
            loB = std::min(loB, v.min); hiB = std::max(hiB, v.max); hasB = true;
        }
    }
    if (!hasI && !hasP && !hasB) return false;
    const int32_t defLo = hasI ? loI : (hasP ? loP : loB);
    const int32_t defHi = hasI ? hiI : (hasP ? hiP : hiB);
    if (!hasI) { loI = defLo; hiI = defHi; }
    if (!hasP) { loP = defLo; hiP = defHi; }
    if (!hasB) { loB = defLo; hiB = defHi; }
    if (minI) *minI = loI; if (maxI) *maxI = hiI;
    if (minP) *minP = loP; if (maxP) *maxP = hiP;
    if (minB) *minB = loB; if (maxB) *maxB = hiB;
    return true;
}

C2ColorAspectsStruct OpenC2Interface::getColorAspects() const {
    auto lk = lock();
    C2ColorAspectsStruct out {};
    if (mColorAspects) {
        out.range = mColorAspects->range;
        out.primaries = mColorAspects->primaries;
        out.transfer = mColorAspects->transfer;
        out.matrix = mColorAspects->matrix;
    }
    return out;
}

C2ColorAspectsStruct OpenC2Interface::getCodedColorAspects() const {
    auto lk = lock();
    C2ColorAspectsStruct out {};
    if (mCodedColorAspects) {
        out.range = mCodedColorAspects->range;
        out.primaries = mCodedColorAspects->primaries;
        out.transfer = mCodedColorAspects->transfer;
        out.matrix = mCodedColorAspects->matrix;
    }
    return out;
}

C2ColorAspectsStruct OpenC2Interface::getDefaultColorAspects() const {
    auto lk = lock();
    C2ColorAspectsStruct out {};
    if (mDefaultColorAspects) {
        out.range = mDefaultColorAspects->range;
        out.primaries = mDefaultColorAspects->primaries;
        out.transfer = mDefaultColorAspects->transfer;
        out.matrix = mDefaultColorAspects->matrix;
    }
    return out;
}

void OpenC2Interface::updateOutputSize(uint32_t width, uint32_t height) {
    auto lk = lock();
    if (mDecSize) {
        mDecSize->width = width;
        mDecSize->height = height;
        if (mMaxSize) {
            UpdateMaxPictureSize(*mMaxSize, *mDecSize, mDesc.codecType == CodecType::HEIC);
        }
    }
}

void OpenC2Interface::updateOutputCrop(uint32_t left, uint32_t top,
                                      uint32_t width, uint32_t height) {
    auto lk = lock();
    if (mDecCrop) {
        mDecCrop->left = left;
        mDecCrop->top = top;
        mDecCrop->width = width;
        mDecCrop->height = height;
    }
}

void OpenC2Interface::updateOutputPixelFormat(uint32_t format) {
    auto lk = lock();
    if (mDecPixelFormat) {
        mDecPixelFormat->value = format;
    }
}

void OpenC2Interface::updateOutputDelay(uint32_t delay) {
    auto lk = lock();
    if (mActualOutputDelay) {
        mActualOutputDelay->value = delay;
    }
}

void OpenC2Interface::resetOutputDelay() {
    auto lk = lock();
    if (mActualOutputDelay) {
        mActualOutputDelay->value = InitialDecoderDelay(mDesc.isSecure, mDesc.isLowLatency);
    }
}

void OpenC2Interface::updateInputMaxBufSize(uint32_t size) {
    auto lk = lock();
    if (mInputMaxBufSize && size > 0) {
        mInputMaxBufSize->value = size;
    }
}

void OpenC2Interface::updateCodedColorAspects(const C2ColorAspectsStruct& aspects) {
    auto lk = lock();
    if (mCodedColorAspects) {
        mCodedColorAspects->range = aspects.range;
        mCodedColorAspects->primaries = aspects.primaries;
        mCodedColorAspects->transfer = aspects.transfer;
        mCodedColorAspects->matrix = aspects.matrix;
    }
    if (mColorAspects && mDefaultColorAspects) {
        mColorAspects->range = (aspects.range != C2Color::RANGE_UNSPECIFIED)
                                   ? aspects.range : mDefaultColorAspects->range;
        mColorAspects->primaries = (aspects.primaries != C2Color::PRIMARIES_UNSPECIFIED)
                                       ? aspects.primaries : mDefaultColorAspects->primaries;
        mColorAspects->transfer = (aspects.transfer != C2Color::TRANSFER_UNSPECIFIED)
                                      ? aspects.transfer : mDefaultColorAspects->transfer;
        mColorAspects->matrix = (aspects.matrix != C2Color::MATRIX_UNSPECIFIED)
                                    ? aspects.matrix : mDefaultColorAspects->matrix;
    }
}

void OpenC2Interface::updateOutputColorAspects(const C2ColorAspectsStruct& aspects) {
    auto lk = lock();
    if (mColorAspects) {
        mColorAspects->range = aspects.range;
        mColorAspects->primaries = aspects.primaries;
        mColorAspects->transfer = aspects.transfer;
        mColorAspects->matrix = aspects.matrix;
    }
}

void OpenC2Interface::updateOutputDataSpace(uint32_t dataSpace) {
    auto lk = lock();
    if (mOutputDataSpace) {
        mOutputDataSpace->value = dataSpace;
    }
}

void OpenC2Interface::updateHdrStaticOutput(const C2HdrStaticMetadataStruct& hdr) {
    auto lk = lock();
    if (mDecHdrStatic) {
        mDecHdrStatic->mastering = hdr.mastering;
        mDecHdrStatic->maxCll = hdr.maxCll;
        mDecHdrStatic->maxFall = hdr.maxFall;
    }
}

bool OpenC2Interface::getDecDeinterlace() const {
    auto lk = lock();
    return mDecDeinterlace && (mDecDeinterlace->value != 0);
}

void OpenC2Interface::updateDecInterlace(int32_t interlaceMode) {
    auto lk = lock();
    if (mDecInterlace) {
        mDecInterlace->value = interlaceMode;
    }
}

// --- OpenC2ComponentInterface ---

OpenC2ComponentInterface::OpenC2ComponentInterface(std::string name,
                                                 c2_node_id_t id,
                                                 std::shared_ptr<OpenC2Interface> helper)
    : mName(std::move(name)), mId(id), mHelper(std::move(helper)) {}

c2_status_t OpenC2ComponentInterface::query_vb(
        const std::vector<C2Param*>& stackParams,
        const std::vector<C2Param::Index>& heapParamIndices,
        c2_blocking_t mayBlock,
        std::vector<std::unique_ptr<C2Param>>* const heapParams) const {
    return mHelper->query(stackParams, heapParamIndices, mayBlock, heapParams);
}

c2_status_t OpenC2ComponentInterface::config_vb(
        const std::vector<C2Param*>& params,
        c2_blocking_t mayBlock,
        std::vector<std::unique_ptr<C2SettingResult>>* const failures) {
    const size_t previousFailures = failures ? failures->size() : 0;
    // CCodec can send the maximum before the picture in the same request.
    // Validate against the new stream size, not the preceding picture.
    std::vector<C2Param*> ordered;
    auto limit = std::find_if(params.begin(), params.end(), [](C2Param* param) {
        auto* size = param ? C2StreamMaxPictureSizeTuning::output::From(param) : nullptr;
        return size && size->stream() == 0;
    });
    if (limit != params.end()) {
        auto picture = std::find_if(limit + 1, params.end(), [](C2Param* param) {
            auto* size = param ? C2StreamPictureSizeInfo::output::From(param) : nullptr;
            return size && size->stream() == 0;
        });
        if (picture != params.end()) {
            ordered = params;
            std::rotate(ordered.begin() + (limit - params.begin()),
                        ordered.begin() + (picture - params.begin()),
                        ordered.begin() + (picture - params.begin()) + 1);
        }
    }
    c2_status_t st = mHelper->config(ordered.empty() ? params : ordered, mayBlock, failures);
    // Some Codec2 helpers return success even when a strict limit was rejected.
    if (st == C2_OK && failures && failures->size() > previousFailures) {
        C2StreamMaxPictureSizeTuning::output limit(0u);
        for (size_t i = previousFailures; i < failures->size(); ++i) {
            const auto& failure = (*failures)[i];
            if (!failure || failure->failure != C2SettingResult::BAD_VALUE) continue;
            const auto& field = failure->field.paramOrField;
            if (field == C2ParamField(&limit, &limit.width) ||
                field == C2ParamField(&limit, &limit.height)) {
                st = C2_BAD_VALUE;
                break;
            }
        }
    }
#ifdef DEBUG
    if (st != C2_OK || (failures && failures->size() > previousFailures)) {
        OPENC2_DEBUG("Config node=%u status=%d inputs=%zu failures=%zu", unsigned(mId),
                     int(st), params.size(), failures ? failures->size() - previousFailures : 0);
    }
#endif
    std::function<void()> cb;
    {
        std::lock_guard<std::mutex> lk(mConfigCbLock);
        cb = mOnConfigCb;
    }
    if (cb) {
        cb();
    }
    return st;
}

c2_status_t OpenC2ComponentInterface::createTunnel_sm(c2_node_id_t) {
    return C2_OMITTED;
}

c2_status_t OpenC2ComponentInterface::releaseTunnel_sm(c2_node_id_t) {
    return C2_OMITTED;
}

c2_status_t OpenC2ComponentInterface::querySupportedParams_nb(
        std::vector<std::shared_ptr<C2ParamDescriptor>>* const params) const {
    return mHelper->querySupportedParams(params);
}

c2_status_t OpenC2ComponentInterface::querySupportedValues_vb(
        std::vector<C2FieldSupportedValuesQuery>& fields,
        c2_blocking_t mayBlock) const {
    return mHelper->querySupportedValues(fields, mayBlock);
}

}  // namespace openc2
