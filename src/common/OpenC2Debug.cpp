/*
 * Copyright (C) 2026 Aman <duckyduckg65@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND.
 * See LICENSE for the full license text.
 */

// Correlate Surface changes, decoder progress, and property-gated domain diagnostics.
#define LOG_TAG "OpenC2Debug"

#include "OpenC2Debug.h"
#include "OpenC2Decoder.h"

#include <C2AllocatorGralloc.h>
#include <sys/system_properties.h>

#include <algorithm>
#include <atomic>
#include <cstring>

namespace openc2 {

namespace {

std::atomic<int> gLegacyLayoutOverride{-1};

bool propEnabled(const char* name) {
    char value[PROP_VALUE_MAX] {};
    if (__system_property_get(name, value) <= 0) return false;
    return !std::strcmp(value, "1") || !std::strcmp(value, "true");
}

uint32_t readPropMask() {
#ifdef DEBUG
    return static_cast<uint32_t>(DebugDomain::All);
#else
    if (propEnabled("vendor.debug.openc2.all")) {
        return static_cast<uint32_t>(DebugDomain::All);
    }
    uint32_t mask = 0;
    char value[PROP_VALUE_MAX] {};
    if (__system_property_get("vendor.debug.openc2.flow", value) > 0) {
        if (!std::strcmp(value, "1") || !std::strcmp(value, "true")) {
            mask |= static_cast<uint32_t>(DebugDomain::Flow);
        }
    } else if (__system_property_get("log.tag.OpenC2Flow", value) > 0 &&
               !std::strcmp(value, "DEBUG")) {
        mask |= static_cast<uint32_t>(DebugDomain::Flow);
    }
    if (propEnabled("vendor.debug.openc2.v4l2")) mask |= static_cast<uint32_t>(DebugDomain::V4l2);
    if (propEnabled("vendor.debug.openc2.enc"))  mask |= static_cast<uint32_t>(DebugDomain::Enc);
    if (propEnabled("vendor.debug.openc2.c2d"))  mask |= static_cast<uint32_t>(DebugDomain::C2d);
    if (propEnabled("vendor.debug.openc2.caps")) mask |= static_cast<uint32_t>(DebugDomain::Caps);
    return mask;
#endif
}

// Cached once per process at service startup.
uint32_t debugMask() {
    static const uint32_t mask = readPropMask();
    return mask;
}

}  // namespace

bool DebugEnabled(DebugDomain domain) {
    return (debugMask() & static_cast<uint32_t>(domain)) != 0;
}

int LegacyVenusLayoutOverride() {
    return gLegacyLayoutOverride.load(std::memory_order_relaxed);
}

void SetLegacyVenusLayoutOverride(int mode) {
    gLegacyLayoutOverride.store(mode, std::memory_order_relaxed);
}

void OpenC2Debug::start(bool secure) {
    *this = {};
    if (secure) return;
    mEnabled = DebugEnabled(DebugDomain::Flow);
}

void OpenC2Debug::sample(const OpenC2Decoder& decoder, int status, int retryMs) {
    if (!mEnabled || !decoder.mInputEverQueued) return;
    const auto now = std::chrono::steady_clock::now();
    if (now < mNextSample && !(retryMs < 0 && status != C2_OK)) return;
    event(decoder, "sample", status, retryMs);
    mNextSample = now + std::chrono::seconds(1);
}

void OpenC2Debug::produced(uint64_t frame) {
    if (!mEnabled) return;
    ++mProduced;
    mLastFrame = frame;
}

void OpenC2Debug::fetched(int fetchStatus, int fenceStatus) {
    if (!mEnabled) return;
    if (fetchStatus == C2_BLOCKING || fetchStatus == C2_TIMED_OUT) ++mFetchBlocked;
    if (fetchStatus == C2_OK && fenceStatus == C2_OK) ++mFetchOk;
    if (fenceStatus != C2_OK) ++mFenceFailures;
}

// The handle records allocation metadata. The framework can migrate the
// underlying block later, so a different generation alone is not a drop.
void OpenC2Debug::block(const OpenC2Decoder& decoder, bool fetched,
                        const C2GraphicBlock& block, uint32_t index) {
    if (!mEnabled) return;
    uint32_t width, height, format, stride, generation = 0, slot = 0;
    uint64_t usage, producer = 0;
    android::_UnwrapNativeCodec2GrallocMetadata(block.handle(), &width, &height, &format,
            &usage, &stride, &generation, &producer, &slot);
    auto& prev = fetched ? mFetch : mDq;
    if (prev.generation == generation && prev.producer == producer) return;
    prev = {generation, producer};
    OPENC2_TRACE("flow node=%u pool=%llu %s gen=%u bq=%llu slot=%u capture=%u",
          unsigned(decoder.mIntf->getId()), static_cast<unsigned long long>(decoder.mBlockPoolId),
          fetched ? "fetch" : "dq", generation, static_cast<unsigned long long>(producer), slot, index);
}

void OpenC2Debug::event(const OpenC2Decoder& decoder, const char* event,
                        int status, int retryMs) const {
    if (!mEnabled) return;
    const auto busy = std::count_if(decoder.mCaptureSlots.begin(), decoder.mCaptureSlots.end(),
                                   [](const auto& slot) { return slot.inUseByDriver; });
    (void)busy;
    OPENC2_TRACE("flow node=%u %s pool=%llu epoch=%llu %s in=%u dq=%u produced=%u released=%u "
          "frame=%llu pending=%zu flight=%zu busy=%zu/%u refs=%zu stash=%zu rbr=%u "
          "paused=%d eos=%d status=%d retryMs=%d budget=%u outstanding=%zu "
          "fetchOk=%u fetchBlocked=%u fenceFailures=%u returned=%u",
          unsigned(decoder.mIntf->getId()), decoder.mDesc.c2Name.c_str(), static_cast<unsigned long long>(decoder.mBlockPoolId),
          static_cast<unsigned long long>(decoder.mPoolEpoch), event, mInputs, mDequeued,
          mProduced, mReleased, static_cast<unsigned long long>(mLastFrame),
          decoder.mPendingWork.size(), decoder.mInFlightWork.size(), size_t(busy), decoder.mCaptureActiveLimit,
          decoder.mDpbHeldRefs.size(), decoder.mDpbStashedBlocks.size(), mRefEvents, decoder.mInputPaused,
          decoder.mEosReached, int(status), retryMs, decoder.mSurfaceBudget, decoder.mOutstandingOutputs,
          mFetchOk, mFetchBlocked, mFenceFailures, mReturned);
}

}  // namespace openc2
