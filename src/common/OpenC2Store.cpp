/*
 * Copyright (C) 2026 Aman <duckyduckg65@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND.
 * See LICENSE for the full license text.
 */

// Create codec components and expose the Codec2 store interface.

#define LOG_TAG "OpenC2Store"

#include "OpenC2Store.h"

#include <C2Config.h>
#include <C2PlatformSupport.h>
#ifndef OPENC2_USE_DMA_HEAP
#include <linux/ion.h>
#include <linux/msm_ion.h>
#include <linux/msm_ion_ids.h>
#endif
#include <system/graphics-base-v1.0.h>

#include <cstring>

#include "OpenC2Decoder.h"
#include "OpenC2Encoder.h"
#include "OpenC2Interface.h"
#include "OpenC2Platform.h"
#include "OpenC2Registry.h"
#include "OpenC2Version.h"

namespace openc2 {

namespace {
#ifdef OPENC2_USE_DMA_HEAP
static constexpr size_t kDmaBufHeapNameMaxLen = 128u;
#ifdef OPENC2_MAINLINE
static constexpr const char* kDmaHeapSystem = "system";
static constexpr const char* kDmaHeapSystemUncached = "system";
static constexpr const char* kDmaHeapSecureBitstream = "system";
#else
static constexpr const char* kDmaHeapSystem = "qcom,system";
static constexpr const char* kDmaHeapSystemUncached = "system-uncached";
static constexpr const char* kDmaHeapSecureBitstream = "qcom,secure-bitstream";
#endif
#else
// Standard Qualcomm ION heap masks & flags from kernel <linux/msm_ion_ids.h> / <linux/msm_ion.h>
static constexpr uint32_t kIonHeapSystem = ION_HEAP(ION_SYSTEM_HEAP_ID);  /* 0x02000000 */
static constexpr uint32_t kIonHeapSecure =
    ION_HEAP(ION_SECURE_HEAP_ID) | ION_HEAP(ION_SECURE_DISPLAY_HEAP_ID);  /* 0x00000c00 */
static constexpr uint32_t kIonFlagsCached = ION_FLAG_CACHED;              /* 0x00000001 */
static constexpr uint32_t kIonFlagsSecureInput =
    ION_FLAG_SECURE | ION_FLAG_CP_BITSTREAM;                              /* 0x80040000 */
static constexpr uint32_t kIonAlign = 4096u;
#endif
}  // namespace

class OpenC2Store::StoreIntf : public C2InterfaceHelper {
public:
    explicit StoreIntf(std::shared_ptr<C2ReflectorHelper> reflector)
        : C2InterfaceHelper(reflector) {
        setDerivedInstance(this);
        if (reflector) {
            reflector->addStructDescriptors<
#ifdef OPENC2_USE_DMA_HEAP
                C2StoreDmaBufUsageInfo,
#else
                C2StoreIonUsageInfo,
#endif
                C2SystemResourceStruct,
                C2FlexiblePixelFormatDescriptorStruct,
                C2StoreFlexiblePixelFormatDescriptorsInfo,
                C2ColorXyStruct,
                C2MasteringDisplayColorVolumeStruct,
                C2GopLayerStruct,
                C2PictureQuantizationStruct,
                C2StreamHdrStaticInfo::input,
                C2StreamHdrStaticInfo::output,
                C2StreamHdr10PlusInfo::input,
                C2StreamHdr10PlusInfo::output,
                C2StreamHdrDynamicMetadataInfo::input,
                C2StreamHdrDynamicMetadataInfo::output,
                C2StreamGopTuning::output,
                C2StreamPictureQuantizationTuning::output,
                C2QtiDecPictureOrderStruct,
                C2QtiEncSliceSpacingStruct,
                C2QtiEncErrorCorrectionStruct,
                C2QtiEncLtrCountStruct,
                C2QtiEncLtrStruct,
                C2QtiEncCapsLtrStruct,
                C2QtiEncInitQpStruct,
                C2QtiEncCapsVtDriverVersionStruct,
                C2QtiEncCapsPreprocStruct,
                C2QtiEncCapsTemporalLayersStruct>();
        }

#ifdef OPENC2_USE_DMA_HEAP
        mDmaBufUsageInfo =
            C2StoreDmaBufUsageInfo::AllocShared(kDmaBufHeapNameMaxLen, 0u, 0u);
        addParameter(
            DefineParam(mDmaBufUsageInfo, "dmabuf-usage")
                .withDefault(mDmaBufUsageInfo)
                .withFields({
                    C2F(mDmaBufUsageInfo, m.usage).any(),
                    C2F(mDmaBufUsageInfo, m.capacity).any(),
                    C2F(mDmaBufUsageInfo, m.allocFlags).any(),
                    C2F(mDmaBufUsageInfo, m.heapName).any(),
                })
                .withSetter(SetDmaBufUsage)
                .build());
#else
        mIonUsageInfo = std::make_shared<C2StoreIonUsageInfo>(0u, 0u);
        addParameter(
            DefineParam(mIonUsageInfo, "ion-usage")
                .withDefault(mIonUsageInfo)
                .withFields({
                    C2F(mIonUsageInfo, usage).any(),
                    C2F(mIonUsageInfo, capacity).any(),
                    C2F(mIonUsageInfo, heapMask).any(),
                    C2F(mIonUsageInfo, allocFlags).any(),
                    C2F(mIonUsageInfo, minAlignment).any(),
                })
                .withSetter(SetIonUsage)
                .build());
#endif

        // MSM8150, Kona and Lahaina use MAX_SUPPORTED_INSTANCES in VIDC.
        auto capacity = C2ResourcesCapacityTuning::AllocShared(1);
        capacity->m.values[0] = C2SystemResourceStruct(kVidcSessionResource, CONST, 16);
        addParameter(
            DefineParam(mResourcesCapacity, C2_PARAMKEY_RESOURCES_CAPACITY)
                .withConstValue(capacity)
                .build());

        // No known reservations outside Codec2. Active Codec2 sessions are
        // accounted for separately through resources.needed.
        addParameter(
            DefineParam(mResourcesExcluded, C2_PARAMKEY_RESOURCES_EXCLUDED)
                .withConstValue(C2ResourcesExcludedTuning::AllocShared(0))
                .build());

        mFlexiblePixelFormats =
            C2StoreFlexiblePixelFormatDescriptorsInfo::AllocShared(2);
#ifdef OPENC2_MAINLINE
        mFlexiblePixelFormats->m.values[0] = C2FlexiblePixelFormatDescriptorStruct{
            PixFmt::HAL_YCBCR_420_888, 8, C2Color::YUV_420, C2Color::SEMIPLANAR_PACKED};
#else
        mFlexiblePixelFormats->m.values[0] = C2FlexiblePixelFormatDescriptorStruct{
            PixFmt::VENUS_NV12, 8, C2Color::YUV_420, C2Color::SEMIPLANAR_PACKED};
#endif
        mFlexiblePixelFormats->m.values[1] = C2FlexiblePixelFormatDescriptorStruct{
            HAL_PIXEL_FORMAT_YV12 /* 0x32315659 */, 8, C2Color::YUV_420,
            C2Color::PLANAR_PACKED};

        addParameter(
            DefineParam(mFlexiblePixelFormats, "describe-color-format")
                .withDefault(mFlexiblePixelFormats)
                .withFields({
                    C2F(mFlexiblePixelFormats, m.values[0].pixelFormat).any(),
                    C2F(mFlexiblePixelFormats, m.values[0].bitDepth).any(),
                    C2F(mFlexiblePixelFormats, m.values[0].subsampling).any(),
                    C2F(mFlexiblePixelFormats, m.values[0].layout).any(),
                })
                .withSetter(SetFlexiblePixelFormats)
                .build());
    }

private:
#ifdef OPENC2_USE_DMA_HEAP
    static C2R SetDmaBufUsage(bool mayBlock __unused, C2P<C2StoreDmaBufUsageInfo>& me) {
        const bool isSecure = (me.v.m.usage & (C2MemoryUsage::READ_PROTECTED |
                                             C2MemoryUsage::WRITE_PROTECTED)) != 0;
        const bool cpuAccess = (me.v.m.usage & (C2MemoryUsage::CPU_READ |
                                              C2MemoryUsage::CPU_WRITE)) != 0;
        const char* heap = isSecure ? kDmaHeapSecureBitstream
                                    : (cpuAccess ? kDmaHeapSystem : kDmaHeapSystemUncached);
        me.set().m.allocFlags = 0;
        const size_t cap = me.v.flexCount();
        if (cap > 0) {
            std::strncpy(me.set().m.heapName, heap, cap - 1);
            me.set().m.heapName[cap - 1] = '\0';
        }
        return C2R::Ok();
    }
#else
    static C2R SetIonUsage(bool mayBlock __unused, C2P<C2StoreIonUsageInfo>& me) {
        const bool isSecure = (me.v.usage & (C2MemoryUsage::READ_PROTECTED |
                                             C2MemoryUsage::WRITE_PROTECTED)) != 0;
        const bool cpuAccess = (me.v.usage & (C2MemoryUsage::CPU_READ |
                                              C2MemoryUsage::CPU_WRITE)) != 0;
        me.set().heapMask = isSecure ? kIonHeapSecure : kIonHeapSystem;
        me.set().allocFlags = isSecure ? kIonFlagsSecureInput
                                       : (cpuAccess ? kIonFlagsCached : 0u);
        me.set().minAlignment = kIonAlign;
        return C2R::Ok();
    }
#endif

    static C2R SetFlexiblePixelFormats(
            bool mayBlock __unused,
            C2P<C2StoreFlexiblePixelFormatDescriptorsInfo>& me) {
        for (size_t i = 0; i < me.v.flexCount(); ++i) {
            auto& d = me.set().m.values[i];
            if (d.pixelFormat == HAL_PIXEL_FORMAT_YV12 /* 0x32315659 */) {
                d.bitDepth = 8;
                d.subsampling = C2Color::YUV_420;
                d.layout = C2Color::PLANAR_PACKED;
            } else if (d.pixelFormat == PixFmt::VENUS_NV12 ||
                       d.pixelFormat == PixFmt::HAL_YCBCR_420_888) {
                d.bitDepth = 8;
                d.subsampling = C2Color::YUV_420;
                d.layout = C2Color::SEMIPLANAR_PACKED;
            }
        }
        return C2R::Ok();
    }

#ifdef OPENC2_USE_DMA_HEAP
    std::shared_ptr<C2StoreDmaBufUsageInfo> mDmaBufUsageInfo;
#else
    std::shared_ptr<C2StoreIonUsageInfo> mIonUsageInfo;
#endif
    std::shared_ptr<C2ResourcesCapacityTuning> mResourcesCapacity;
    std::shared_ptr<C2ResourcesExcludedTuning> mResourcesExcluded;
    std::shared_ptr<C2StoreFlexiblePixelFormatDescriptorsInfo> mFlexiblePixelFormats;
};

std::shared_ptr<C2ComponentStore> OpenC2Store::Create() {
    return std::make_shared<OpenC2Store>();
}

OpenC2Store::OpenC2Store()
    : mReflector(std::make_shared<C2ReflectorHelper>()),
      mStoreIntf(std::make_shared<StoreIntf>(mReflector)) {
    for (const auto& d : GetCodecDescriptors()) {
        auto t = std::make_shared<C2Component::Traits>();
        t->name = d.c2Name;
        t->domain = d.domain;
        t->kind = d.kind;
        t->rank = d.rank;
        t->mediaType = d.mediaType;
        t->owner = "default";
        if (!d.alias.empty()) {
            t->aliases.push_back(d.alias);
        }
        mTraits.push_back(t);
    }
    OPENC2_INFO("OpenC2 v%s initialized with %zu codecs (platform=%s, venus_layout=%s)",
          OPENC2_VERSION_STRING, mTraits.size(),
          OpenC2Platform::BoardPlatform().empty() ? "default" : OpenC2Platform::BoardPlatform().c_str(),
          OpenC2Platform::IsLegacyVenusLayout() ? "128x32" : "512x512");
}

c2_status_t OpenC2Store::createComponent(
        C2String name,
        std::shared_ptr<C2Component>* const component) {
    if (!component) {
        return C2_BAD_VALUE;
    }
    component->reset();

    const CodecDescriptor* desc = FindCodecDescriptor(name);
    if (!desc) {
        OPENC2_WARN("createComponent: unknown codec '%s'", name.c_str());
        return C2_NOT_FOUND;
    }

    if (desc->kind != C2Component::KIND_DECODER && desc->kind != C2Component::KIND_ENCODER) {
        return C2_BAD_VALUE;
    }
    c2_node_id_t id = mNextNodeId.fetch_add(1);
    auto helper = std::make_shared<OpenC2Interface>(*desc, mReflector);
    if (desc->kind == C2Component::KIND_DECODER) {
        *component = std::make_shared<OpenC2Decoder>(*desc, id, helper);
    } else if (desc->kind == C2Component::KIND_ENCODER) {
        *component = std::make_shared<OpenC2Encoder>(*desc, id, helper);
    }
    OPENC2_INFO("Created %s (secure=%d, id=%u)",
          desc->c2Name.c_str(), desc->isSecure ? 1 : 0, id);
    return C2_OK;
}

c2_status_t OpenC2Store::createInterface(
        C2String name,
        std::shared_ptr<C2ComponentInterface>* const interface) {
    if (!interface) {
        return C2_BAD_VALUE;
    }
    interface->reset();

    const CodecDescriptor* desc = FindCodecDescriptor(name);
    if (!desc) {
        return C2_NOT_FOUND;
    }

    if (desc->kind != C2Component::KIND_DECODER && desc->kind != C2Component::KIND_ENCODER) {
        return C2_BAD_VALUE;
    }
    auto helper = std::make_shared<OpenC2Interface>(*desc, mReflector);
    *interface = std::make_shared<OpenC2ComponentInterface>(
        desc->c2Name, mNextNodeId.fetch_add(1), helper);
    return C2_OK;
}

std::vector<std::shared_ptr<const C2Component::Traits>> OpenC2Store::listComponents() {
    return mTraits;
}

c2_status_t OpenC2Store::copyBuffer(
        std::shared_ptr<C2GraphicBuffer>,
        std::shared_ptr<C2GraphicBuffer>) {
    return C2_OMITTED;
}

c2_status_t OpenC2Store::query_sm(
        const std::vector<C2Param*>& stackParams,
        const std::vector<C2Param::Index>& heapParamIndices,
        std::vector<std::unique_ptr<C2Param>>* const heapParams) const {
    return mStoreIntf->query(stackParams, heapParamIndices, C2_MAY_BLOCK, heapParams);
}

c2_status_t OpenC2Store::config_sm(
        const std::vector<C2Param*>& params,
        std::vector<std::unique_ptr<C2SettingResult>>* const failures) {
    return mStoreIntf->config(params, C2_MAY_BLOCK, failures);
}

std::shared_ptr<C2ParamReflector> OpenC2Store::getParamReflector() const {
    return mReflector;
}

c2_status_t OpenC2Store::querySupportedParams_nb(
        std::vector<std::shared_ptr<C2ParamDescriptor>>* const params) const {
    return mStoreIntf->querySupportedParams(params);
}

c2_status_t OpenC2Store::querySupportedValues_sm(
        std::vector<C2FieldSupportedValuesQuery>& fields) const {
    return mStoreIntf->querySupportedValues(fields, C2_MAY_BLOCK);
}

}  // namespace openc2
