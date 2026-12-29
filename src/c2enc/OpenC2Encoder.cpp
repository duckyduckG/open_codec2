/*
 * Copyright (C) 2026 Aman <duckyduckg65@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND.
 * See LICENSE for the full license text.
 */

// Queue graphic input for Venus and return compressed access units to Codec2.

#define LOG_TAG "OpenC2Encoder"

#include "OpenC2Encoder.h"
#include "OpenC2BufferAlignment.h"
#include "OpenC2FastCV.h"

#include <C2Buffer.h>
#include <C2Config.h>
#include <C2PlatformSupport.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/stat.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>

#include "OpenC2Caps.h"
#include "OpenC2ColorUtils.h"
#include "OpenC2Perf.h"
#include "OpenC2Gralloc.h"
#include "OpenC2VendorXML.h"

namespace openc2 {

namespace {

static constexpr uint32_t kDefaultEncInSlots = 6;
static constexpr uint32_t kDefaultEncOutSlots = 4;
static constexpr int kFlushTimeoutMs = 2000;

static bool IsValidBlur(int32_t value, uint32_t width, uint32_t height) {
    if (value >= 0 && value <= 2) return true;
    if (value < 0) return false;
    const uint32_t w = static_cast<uint32_t>(value) >> 16;
    const uint32_t h = static_cast<uint32_t>(value) & 0xffff;
    return w > 0 && h > 0 && w <= width && h <= height;
}

static int32_t C2BitrateModeToV4l2(uint32_t mode, int32_t vendorMode, bool isCq, bool isMainline) {
    if (isMainline) {
        // Upstream Linux V4L2 bitrate modes: VBR=0, CBR=1, CQ=2.
        if (isCq) return kMainlineBitrateModeCq;
        if (mode == C2Config::BITRATE_CONST || mode == C2Config::BITRATE_CONST_SKIP_ALLOWED) {
            return kMainlineBitrateModeCbr;
        }
        return kMainlineBitrateModeVbr;
    }
#ifdef OPENC2_MAINLINE
    (void)vendorMode;
    return isCq ? kMainlineBitrateModeCq : kMainlineBitrateModeVbr;
#else
    if (isCq) {
        return V4L2_MPEG_VIDEO_BITRATE_MODE_CQ;
    }
    constexpr int32_t kQcRcModeMbrCfr = 0x7F000001;
    constexpr int32_t kQcRcModeMbrVfr = 0x7F000002;
    constexpr int32_t kQcRcModeCbrVfr = 0x7F000003;
    if (vendorMode == kQcRcModeMbrCfr) {
        return V4L2_MPEG_VIDEO_BITRATE_MODE_MBR;
    }
    if (vendorMode == kQcRcModeMbrVfr) {
        return V4L2_MPEG_VIDEO_BITRATE_MODE_MBR_VFR;
    }
    if (vendorMode == kQcRcModeCbrVfr) {
        return V4L2_MPEG_VIDEO_BITRATE_MODE_CBR_VFR;
    }
    switch (mode) {
        case C2Config::BITRATE_CONST:
            return V4L2_MPEG_VIDEO_BITRATE_MODE_CBR;
        case C2Config::BITRATE_CONST_SKIP_ALLOWED:
            return V4L2_MPEG_VIDEO_BITRATE_MODE_CBR_VFR;
        case C2Config::BITRATE_VARIABLE:
        default:
            return V4L2_MPEG_VIDEO_BITRATE_MODE_VBR;
    }
#endif
}

static int32_t C2AvcProfileToV4l2(uint32_t profile) {
    switch (profile) {
        case C2Config::PROFILE_AVC_BASELINE:
            return V4L2_MPEG_VIDEO_H264_PROFILE_BASELINE;
        case C2Config::PROFILE_AVC_CONSTRAINED_BASELINE:
            return V4L2_MPEG_VIDEO_H264_PROFILE_CONSTRAINED_BASELINE;
        case C2Config::PROFILE_AVC_MAIN:
            return V4L2_MPEG_VIDEO_H264_PROFILE_MAIN;
        case C2Config::PROFILE_AVC_CONSTRAINED_HIGH:
            return V4L2_MPEG_VIDEO_H264_PROFILE_CONSTRAINED_HIGH;
        case C2Config::PROFILE_AVC_HIGH:
        default:
            return V4L2_MPEG_VIDEO_H264_PROFILE_HIGH;
    }
}

static int32_t C2AvcLevelToV4l2(uint32_t level) {
    switch (level) {
        case C2Config::LEVEL_AVC_1:
            return V4L2_MPEG_VIDEO_H264_LEVEL_1_0;
        case C2Config::LEVEL_AVC_1B:
            return V4L2_MPEG_VIDEO_H264_LEVEL_1B;
        case C2Config::LEVEL_AVC_1_1:
            return V4L2_MPEG_VIDEO_H264_LEVEL_1_1;
        case C2Config::LEVEL_AVC_1_2:
            return V4L2_MPEG_VIDEO_H264_LEVEL_1_2;
        case C2Config::LEVEL_AVC_1_3:
            return V4L2_MPEG_VIDEO_H264_LEVEL_1_3;
        case C2Config::LEVEL_AVC_2:
            return V4L2_MPEG_VIDEO_H264_LEVEL_2_0;
        case C2Config::LEVEL_AVC_2_1:
            return V4L2_MPEG_VIDEO_H264_LEVEL_2_1;
        case C2Config::LEVEL_AVC_2_2:
            return V4L2_MPEG_VIDEO_H264_LEVEL_2_2;
        case C2Config::LEVEL_AVC_3:
            return V4L2_MPEG_VIDEO_H264_LEVEL_3_0;
        case C2Config::LEVEL_AVC_3_1:
            return V4L2_MPEG_VIDEO_H264_LEVEL_3_1;
        case C2Config::LEVEL_AVC_3_2:
            return V4L2_MPEG_VIDEO_H264_LEVEL_3_2;
        case C2Config::LEVEL_AVC_4:
            return V4L2_MPEG_VIDEO_H264_LEVEL_4_0;
        case C2Config::LEVEL_AVC_4_1:
            return V4L2_MPEG_VIDEO_H264_LEVEL_4_1;
        case C2Config::LEVEL_AVC_4_2:
            return V4L2_MPEG_VIDEO_H264_LEVEL_4_2;
        case C2Config::LEVEL_AVC_5:
            return V4L2_MPEG_VIDEO_H264_LEVEL_5_0;
        case C2Config::LEVEL_AVC_5_1:
            return V4L2_MPEG_VIDEO_H264_LEVEL_5_1;
        case C2Config::LEVEL_AVC_5_2:
            return V4L2_MPEG_VIDEO_H264_LEVEL_5_2;
        case C2Config::LEVEL_AVC_6:
            return V4L2_MPEG_VIDEO_H264_LEVEL_6_0;
        case C2Config::LEVEL_AVC_6_1:
            return V4L2_MPEG_VIDEO_H264_LEVEL_6_1;
        case C2Config::LEVEL_AVC_6_2:
            return V4L2_MPEG_VIDEO_H264_LEVEL_6_2;
        default:
            return V4L2_MPEG_VIDEO_H264_LEVEL_5_1;
    }
}

static int32_t C2HevcProfileToV4l2(uint32_t profile) {
    switch (profile) {
        case C2Config::PROFILE_HEVC_MAIN_10:
            return V4L2_MPEG_VIDEO_HEVC_PROFILE_MAIN_10;
        case C2Config::PROFILE_HEVC_MAIN_STILL:
            return V4L2_MPEG_VIDEO_HEVC_PROFILE_MAIN_STILL_PICTURE;
        case C2Config::PROFILE_HEVC_MAIN:
        default:
            return V4L2_MPEG_VIDEO_HEVC_PROFILE_MAIN;
    }
}

static void C2HevcLevelToV4l2(uint32_t level, int32_t* outLevel, int32_t* outTier) {
    int32_t tier = V4L2_MPEG_VIDEO_HEVC_TIER_MAIN;
    int32_t lvl = V4L2_MPEG_VIDEO_HEVC_LEVEL_5_1;
    if (level >= VendorProfileLevel::kHevcHigh1 &&
        level <= VendorProfileLevel::kHevcHigh1 + V4L2_MPEG_VIDEO_HEVC_LEVEL_3_1) {
        tier = V4L2_MPEG_VIDEO_HEVC_TIER_HIGH;
        if (outLevel) *outLevel = static_cast<int32_t>(level - VendorProfileLevel::kHevcHigh1);
        if (outTier) *outTier = tier;
        return;
    }
    switch (level) {
        case C2Config::LEVEL_HEVC_MAIN_1:
            lvl = V4L2_MPEG_VIDEO_HEVC_LEVEL_1;
            break;
        case C2Config::LEVEL_HEVC_MAIN_2:
            lvl = V4L2_MPEG_VIDEO_HEVC_LEVEL_2;
            break;
        case C2Config::LEVEL_HEVC_MAIN_2_1:
            lvl = V4L2_MPEG_VIDEO_HEVC_LEVEL_2_1;
            break;
        case C2Config::LEVEL_HEVC_MAIN_3:
            lvl = V4L2_MPEG_VIDEO_HEVC_LEVEL_3;
            break;
        case C2Config::LEVEL_HEVC_MAIN_3_1:
            lvl = V4L2_MPEG_VIDEO_HEVC_LEVEL_3_1;
            break;
        case C2Config::LEVEL_HEVC_MAIN_4:
            lvl = V4L2_MPEG_VIDEO_HEVC_LEVEL_4;
            break;
        case C2Config::LEVEL_HEVC_HIGH_4:
            lvl = V4L2_MPEG_VIDEO_HEVC_LEVEL_4;
            tier = V4L2_MPEG_VIDEO_HEVC_TIER_HIGH;
            break;
        case C2Config::LEVEL_HEVC_MAIN_4_1:
            lvl = V4L2_MPEG_VIDEO_HEVC_LEVEL_4_1;
            break;
        case C2Config::LEVEL_HEVC_HIGH_4_1:
            lvl = V4L2_MPEG_VIDEO_HEVC_LEVEL_4_1;
            tier = V4L2_MPEG_VIDEO_HEVC_TIER_HIGH;
            break;
        case C2Config::LEVEL_HEVC_MAIN_5:
            lvl = V4L2_MPEG_VIDEO_HEVC_LEVEL_5;
            break;
        case C2Config::LEVEL_HEVC_HIGH_5:
            lvl = V4L2_MPEG_VIDEO_HEVC_LEVEL_5;
            tier = V4L2_MPEG_VIDEO_HEVC_TIER_HIGH;
            break;
        case C2Config::LEVEL_HEVC_MAIN_5_1:
            lvl = V4L2_MPEG_VIDEO_HEVC_LEVEL_5_1;
            break;
        case C2Config::LEVEL_HEVC_HIGH_5_1:
            lvl = V4L2_MPEG_VIDEO_HEVC_LEVEL_5_1;
            tier = V4L2_MPEG_VIDEO_HEVC_TIER_HIGH;
            break;
        case C2Config::LEVEL_HEVC_MAIN_5_2:
            lvl = V4L2_MPEG_VIDEO_HEVC_LEVEL_5_2;
            break;
        case C2Config::LEVEL_HEVC_HIGH_5_2:
            lvl = V4L2_MPEG_VIDEO_HEVC_LEVEL_5_2;
            tier = V4L2_MPEG_VIDEO_HEVC_TIER_HIGH;
            break;
        case C2Config::LEVEL_HEVC_MAIN_6:
            lvl = V4L2_MPEG_VIDEO_HEVC_LEVEL_6;
            break;
        case C2Config::LEVEL_HEVC_HIGH_6:
            lvl = V4L2_MPEG_VIDEO_HEVC_LEVEL_6;
            tier = V4L2_MPEG_VIDEO_HEVC_TIER_HIGH;
            break;
        case C2Config::LEVEL_HEVC_MAIN_6_1:
            lvl = V4L2_MPEG_VIDEO_HEVC_LEVEL_6_1;
            break;
        case C2Config::LEVEL_HEVC_HIGH_6_1:
            lvl = V4L2_MPEG_VIDEO_HEVC_LEVEL_6_1;
            tier = V4L2_MPEG_VIDEO_HEVC_TIER_HIGH;
            break;
        case C2Config::LEVEL_HEVC_MAIN_6_2:
            lvl = V4L2_MPEG_VIDEO_HEVC_LEVEL_6_2;
            break;
        case C2Config::LEVEL_HEVC_HIGH_6_2:
            lvl = V4L2_MPEG_VIDEO_HEVC_LEVEL_6_2;
            tier = V4L2_MPEG_VIDEO_HEVC_TIER_HIGH;
            break;
        default:
            break;
    }
    if (outLevel) *outLevel = lvl;
    if (outTier) *outTier = tier;
}

static bool NeedsC2dConversion(const GraphicHandleInfo& ginfo) {
    // Convert both RGB variants before QBUF. Some Venus firmware advertises
    // RGBA input even though its native encoder cannot consume it.
    return ginfo.format == PixFmt::HAL_RGBA_8888 || ginfo.format == PixFmt::HAL_RGBX_8888;
}

// Extract Annex-B CSD NALUs (AVC: SPS=7/PPS=8, HEVC: VPS=32/SPS=33/PPS=34)
// when Venus prepends them to the first keyframe instead of sending a separate CSD buffer.
static void ExtractAnnexBCsd(CodecType codec, const uint8_t* data, size_t len,
                             std::vector<uint8_t>* outCsd) {
    if (!data || len < 5 || !outCsd) return;
    if (codec != CodecType::AVC && codec != CodecType::HEVC && codec != CodecType::HEIC) {
        return;
    }

    auto findStartCode = [&](size_t from, size_t* scLen) -> size_t {
        for (size_t i = from; i + 3 < len; ++i) {
            if (data[i] == 0 && data[i + 1] == 0) {
                if (data[i + 2] == 1) {
                    *scLen = 3;
                    return i;
                }
                if (i + 4 < len && data[i + 2] == 0 && data[i + 3] == 1) {
                    *scLen = 4;
                    return i;
                }
            }
        }
        return len;
    };

    size_t scLen = 0;
    size_t pos = findStartCode(0, &scLen);
    while (pos < len) {
        size_t nalStart = pos + scLen;
        if (nalStart >= len) break;
        size_t nextScLen = 0;
        size_t nextPos = findStartCode(nalStart, &nextScLen);

        bool isCsdNal = false;
        if (codec == CodecType::AVC) {
            uint8_t nalType = data[nalStart] & 0x1F;
            isCsdNal = (nalType == 7 || nalType == 8);
        } else {
            uint8_t nalType = (data[nalStart] >> 1) & 0x3F;
            isCsdNal = (nalType == 32 || nalType == 33 || nalType == 34);
        }

        if (isCsdNal) {
            outCsd->insert(outCsd->end(), data + pos, data + nextPos);
        }
        pos = nextPos;
        scLen = nextScLen;
    }
}

static bool IsAnnexBKeyframe(CodecType codec, const uint8_t* data, size_t len) {
    if (!data || len < 5) return false;
    if (codec != CodecType::AVC && codec != CodecType::HEVC && codec != CodecType::HEIC) {
        return false;
    }
    for (size_t i = 0; i + 4 < len; ++i) {
        if (data[i] == 0 && data[i + 1] == 0) {
            size_t nalStart = len;
            if (data[i + 2] == 1) {
                nalStart = i + 3;
            } else if (data[i + 2] == 0 && data[i + 3] == 1) {
                nalStart = i + 4;
            }
            if (nalStart < len) {
                if (codec == CodecType::AVC) {
                    uint8_t nalType = data[nalStart] & 0x1F;
                    if (nalType == 5) return true;  // IDR slice
                } else {
                    uint8_t nalType = (data[nalStart] >> 1) & 0x3F;
                    if (nalType >= 16 && nalType <= 21) return true;  // BLA/IDR/CRA IRAP
                }
                i = nalStart;
            }
        }
    }
    return false;
}

}  // namespace

OpenC2Encoder::OpenC2Encoder(const CodecDescriptor& desc,
                           c2_node_id_t id,
                           std::shared_ptr<OpenC2Interface> intfHelper)
    : mDesc(desc),
      mIntfHelper(std::move(intfHelper)),
      mIntf(std::make_shared<OpenC2ComponentInterface>(desc.c2Name, id, mIntfHelper)) {}

OpenC2Encoder::~OpenC2Encoder() {
    release();
}

std::shared_ptr<C2ComponentInterface> OpenC2Encoder::intf() {
    return mIntf;
}

c2_status_t OpenC2Encoder::setListener_vb(
        const std::shared_ptr<Listener>& listener,
        c2_blocking_t) {
    std::lock_guard<std::mutex> lk(mLock);
    if (mState == State::RELEASED) return C2_BAD_STATE;
    mListener = listener;
    return C2_OK;
}

c2_status_t OpenC2Encoder::announce_nb(const std::vector<C2WorkOutline>&) {
    return C2_OMITTED;
}

c2_status_t OpenC2Encoder::start() {
    std::unique_lock<std::mutex> lk(mLock);
    if (mState == State::RELEASED || mState == State::RUNNING) {
        return C2_BAD_STATE;
    }

    OPENC2_DLOG(Enc, "[%s] start %ux%u secure=%d",
                mDesc.c2Name.c_str(), mIntfHelper->getWidth(), mIntfHelper->getHeight(),
                mDesc.isSecure ? 1 : 0);
    mHwError = false;
    mFlushing = false;
    mFlushDoneMask = 0;
    mInputConfigured = false;
    mUsesC2d = false;
    mUsesYv12 = false;
    mC2d.reset();
    mCaptureStreamingStarted = false;
    mAppliedGrallocColor = false;
    mLastV4l2InFmt = 0;
    mPendingCsd.clear();
    mSentCsd = false;
    mBlockPool.reset();
    mBlockPoolId = UINT64_MAX;
    mWorkerStop = false;

    if (!initV4l2Locked()) {
        teardownV4l2Locked(lk);
        return C2_CORRUPTED;
    }

    mState = State::RUNNING;
    mWorkerThread = std::thread(&OpenC2Encoder::workerLoop, this);
    OPENC2_INFO("[%s] started (secure=%d, %ux%u, br=%u, capBufs=%u, capSize=%u)",
          mDesc.c2Name.c_str(), mDesc.isSecure ? 1 : 0,
          mIntfHelper->getWidth(), mIntfHelper->getHeight(),
          mLastBitrate, mCaptureBufCount, mCaptureBufSize);
    return C2_OK;
}

void OpenC2Encoder::flushBeforeStopLocked(std::unique_lock<std::mutex>& lk) {
    if (!mV4l2.isOpen() || mHwError) return;
    if (!mV4l2.isStreaming(V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE) ||
        !mV4l2.isStreaming(V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE)) {
        return;
    }
    auto anySlotInDriver = [&]() -> bool {
        for (const auto& s : mOutputSlots) if (s.inUseByDriver) return true;
        for (const auto& s : mCaptureSlots) if (s.inUseByDriver) return true;
        return false;
    };
    if (!anySlotInDriver()) return;

    // Flush both ports and drain all active VB2 buffers
    // while the poll thread is still running so kernel 5.4 msm_vidc_streamoff -> __vb2_queue_cancel
    // never warns "stop_streaming operation is leaving buf ... in active state".
    ++mFlushEpoch;
    mFlushing = true;
    mFlushDoneMask = 0;
    OPENC2_DLOG(Enc, "[%s] flushBeforeStop epoch=%llu inFlight=%zu pending=%zu",
                mDesc.c2Name.c_str(), static_cast<unsigned long long>(mFlushEpoch),
                mInFlightWork.size(), mPendingWork.size());
    constexpr uint32_t expected = V4L2_CMD_FLUSH_OUTPUT | V4L2_CMD_FLUSH_CAPTURE;
    if (mV4l2.isMainlineVenus()) {
        (void)mV4l2.flush(expected);
    } else if (mV4l2.flush(expected)) {
        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
        mFlushCv.wait_until(lk, deadline, [&] {
            return mHwError ||
                   (((mFlushDoneMask & expected) == expected) && !anySlotInDriver());
        });
    }
    mFlushing = false;
}

c2_status_t OpenC2Encoder::stop() {
    {
        std::lock_guard<std::mutex> lk(mLock);
        if (mState != State::RUNNING) {
            return C2_BAD_STATE;
        }
        mState = State::STOPPING;
        mWorkerStop = true;
        notifyWorkerLocked();
        mFlushCv.notify_all();
    }
    if (mWorkerThread.joinable()) {
        mWorkerThread.join();
    }
    {
        std::unique_lock<std::mutex> lk(mLock);
        flushBeforeStopLocked(lk);
    }
    mV4l2.stopPollThread();
    std::unique_lock<std::mutex> lk(mLock);
    teardownV4l2Locked(lk);
    mPendingWork.clear();
    mInFlightWork.clear();
    mPendingCsd.clear();
    mBlockPool.reset();
    mBlockPoolId = UINT64_MAX;
    mState = State::STOPPED;
    OPENC2_INFO("[%s] stopped", mDesc.c2Name.c_str());
    return C2_OK;
}

c2_status_t OpenC2Encoder::reset() {
    {
        std::lock_guard<std::mutex> lk(mLock);
        if (mState == State::RELEASED || mState == State::STOPPING) return C2_BAD_STATE;
        mState = State::STOPPING;
        mWorkerStop = true;
        notifyWorkerLocked();
        mFlushCv.notify_all();
    }
    if (mWorkerThread.joinable()) {
        mWorkerThread.join();
    }
    {
        std::unique_lock<std::mutex> lk(mLock);
        flushBeforeStopLocked(lk);
    }
    mV4l2.stopPollThread();
    std::unique_lock<std::mutex> lk(mLock);
    teardownV4l2Locked(lk);
    mPendingWork.clear();
    mInFlightWork.clear();
    mPendingCsd.clear();
    mBlockPool.reset();
    mBlockPoolId = UINT64_MAX;
    mState = State::STOPPED;
    return C2_OK;
}

c2_status_t OpenC2Encoder::release() {
    {
        std::lock_guard<std::mutex> lk(mLock);
        if (mState == State::RELEASED) return C2_OK;
        if (mState == State::STOPPING) return C2_BAD_STATE;
        mState = State::STOPPING;
        mWorkerStop = true;
        notifyWorkerLocked();
        mFlushCv.notify_all();
    }
    if (mWorkerThread.joinable()) {
        mWorkerThread.join();
    }
    {
        std::unique_lock<std::mutex> lk(mLock);
        flushBeforeStopLocked(lk);
    }
    mV4l2.stopPollThread();
    std::unique_lock<std::mutex> lk(mLock);
    teardownV4l2Locked(lk);
    mPendingWork.clear();
    mInFlightWork.clear();
    mPendingCsd.clear();
    mBlockPool.reset();
    mListener.reset();
    mState = State::RELEASED;
    return C2_OK;
}

c2_status_t OpenC2Encoder::queue_nb(std::list<std::unique_ptr<C2Work>>* const items) {
    if (!items) return C2_BAD_VALUE;
    std::lock_guard<std::mutex> lk(mLock);
    if (mState != State::RUNNING || mWorkerStop) return C2_BAD_STATE;
    if (mHwError) return C2_CORRUPTED;
    if (std::any_of(items->begin(), items->end(), [](const auto& work) { return !work; })) {
        return C2_BAD_VALUE;
    }
    while (!items->empty()) {
        mPendingWork.push_back(std::move(items->front()));
        items->pop_front();
    }
    notifyWorkerLocked();
    return C2_OK;
}

c2_status_t OpenC2Encoder::flush_sm(
        flush_mode_t mode,
        std::list<std::unique_ptr<C2Work>>* const flushedWork) {
    if (mode != FLUSH_COMPONENT && mode != FLUSH_CHAIN) {
        return C2_OMITTED;
    }
    std::unique_lock<std::mutex> lk(mLock);
    if (mState != State::RUNNING || mWorkerStop) return C2_BAD_STATE;
    if (mHwError) return C2_CORRUPTED;

    ++mFlushEpoch;
    mFlushing = true;
    mFlushDoneMask = 0;
    OPENC2_DLOG(Enc, "[%s] flush_sm epoch=%llu inFlight=%zu pending=%zu",
                mDesc.c2Name.c_str(), static_cast<unsigned long long>(mFlushEpoch),
                mInFlightWork.size(), mPendingWork.size());

    const bool outWasStreaming = mV4l2.isStreaming(V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE);
    const bool capWasStreaming = mV4l2.isStreaming(V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE);

    auto anySlotInDriver = [&]() -> bool {
        for (const auto& s : mOutputSlots) if (s.inUseByDriver) return true;
        for (const auto& s : mCaptureSlots) if (s.inUseByDriver) return true;
        return false;
    };

    if (outWasStreaming && capWasStreaming) {
        if (mV4l2.isMainlineVenus()) {
            // Mainline qcom-venus flushes synchronously via STREAMOFF (no V4L2_CMD_FLUSH event).
            const bool outputStopped = mV4l2.streamOff(V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE);
            const bool captureStopped = mV4l2.streamOff(V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE);
            if (!outputStopped || !captureStopped) {
                mFlushing = false;
                lk.unlock();
                onV4l2FatalError(V4L2_EVENT_MSM_VIDC_SYS_ERROR);
                return C2_CORRUPTED;
            }
            for (auto& s : mOutputSlots) {
                if (s.importedHandle) {
                    OpenC2Gralloc::Get().freeImportedBuffer(s.importedHandle);
                    s.importedHandle = nullptr;
                }
                s.heldC2Buf.reset();
                s.inUseByDriver = false;
                s.assignedInode = 0;
            }
            for (auto& s : mCaptureSlots) {
                s.secureBlock.reset();
                s.dmabufFd = -1;
                s.allocSize = 0;
                s.inUseByDriver = false;
            }
            // Mainline venus_helper_vb2_stop_streaming() calls hfi_session_deinit();
            // re-issue REQBUFS(0) + REQBUFS(N) so venc_queue_setup() calls venc_init_session()
            // before STREAMON.
            uint32_t actualCap = 0;
            if (!mV4l2.reqBufs(V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, 0) ||
                !mV4l2.reqBufs(V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, mCaptureBufCount, &actualCap) ||
                actualCap == 0) {
                mFlushing = false;
                lk.unlock();
                onV4l2FatalError(V4L2_EVENT_MSM_VIDC_SYS_ERROR);
                return C2_CORRUPTED;
            }
            if (mInputConfigured && mOutputBufCount > 0) {
                uint32_t actualIn = 0;
                if (!mV4l2.reqBufs(V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, 0) ||
                    !mV4l2.reqBufs(V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, mOutputBufCount, &actualIn) ||
                    actualIn == 0) {
                    mFlushing = false;
                    lk.unlock();
                    onV4l2FatalError(V4L2_EVENT_MSM_VIDC_SYS_ERROR);
                    return C2_CORRUPTED;
                }
            }
            if (!queueAllNonSecureCaptureSlotsLocked() ||
                !mV4l2.streamOn(V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE)) {
                mFlushing = false;
                lk.unlock();
                onV4l2FatalError(V4L2_EVENT_MSM_VIDC_SYS_ERROR);
                return C2_CORRUPTED;
            }
        } else {
        // msm_vidc only transitions Venus FW to START state once BOTH ports
        // have called STREAMON. Skip V4L2_CMD_FLUSH if only one port has streamed on.
        constexpr uint32_t expected = V4L2_CMD_FLUSH_OUTPUT | V4L2_CMD_FLUSH_CAPTURE;
        if (mV4l2.flush(expected)) {
            auto deadline = std::chrono::steady_clock::now() +
                            std::chrono::milliseconds(kFlushTimeoutMs);
            mFlushCv.wait_until(lk, deadline, [&] {
                return mWorkerStop || mHwError ||
                       (((mFlushDoneMask & expected) == expected) && !anySlotInDriver());
            });
        }
        if (mHwError) {
            mFlushing = false;
            return C2_CORRUPTED;
        }
        if (mWorkerStop) {
            mFlushing = false;
            return C2_BAD_STATE;
        }
        if (anySlotInDriver()) {
            const bool outputStopped = mV4l2.streamOff(V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE);
            const bool captureStopped = mV4l2.streamOff(V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE);
            if (!outputStopped || !captureStopped) {
                mFlushing = false;
                lk.unlock();
                onV4l2FatalError(V4L2_EVENT_MSM_VIDC_SYS_ERROR);
                return C2_CORRUPTED;
            }
            for (auto& s : mOutputSlots) {
                if (s.importedHandle) {
                    OpenC2Gralloc::Get().freeImportedBuffer(s.importedHandle);
                    s.importedHandle = nullptr;
                }
                s.heldC2Buf.reset();
                s.inUseByDriver = false;
                s.assignedInode = 0;
            }
            for (auto& s : mCaptureSlots) {
                s.secureBlock.reset();
                s.dmabufFd = -1;
                s.allocSize = 0;
                s.inUseByDriver = false;
            }
            if (!mDesc.isSecure) {
                if (!queueAllNonSecureCaptureSlotsLocked() ||
                    !mV4l2.streamOn(V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE)) {
                    mFlushing = false;
                    lk.unlock();
                    onV4l2FatalError(V4L2_EVENT_MSM_VIDC_SYS_ERROR);
                    return C2_CORRUPTED;
                }
            } else {
                mCaptureStreamingStarted = false;
            }
        }
        }
    } else if (anySlotInDriver()) {
        // Wait for any unlocked conversion holding a slot reservation before STREAMON.
        auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::milliseconds(kFlushTimeoutMs);
        mFlushCv.wait_until(lk, deadline, [&] {
            return mWorkerStop || mHwError || !anySlotInDriver();
        });
        for (auto& s : mOutputSlots) s.inUseByDriver = false;
    }
    mHeicTilesEmitted = 0u;

    auto collect = [&](std::unique_ptr<C2Work> w) {
        if (flushedWork && w) flushedWork->push_back(std::move(w));
    };
    while (!mInFlightWork.empty()) {
        collect(std::move(mInFlightWork.front()));
        mInFlightWork.pop_front();
    }
    while (!mPendingWork.empty()) {
        collect(std::move(mPendingWork.front()));
        mPendingWork.pop_front();
    }
    mPendingCsd.clear();
    mDrainNoEosPending = false;
    mDrainNoEosActive = false;
    mFlushing = false;
    if (!mDesc.isSecure && mCaptureStreamingStarted && !queueAllNonSecureCaptureSlotsLocked()) {
        lk.unlock();
        onV4l2FatalError(V4L2_EVENT_MSM_VIDC_SYS_ERROR);
        return C2_CORRUPTED;
    }
    notifyWorkerLocked();
    return C2_OK;
}

c2_status_t OpenC2Encoder::drain_nb(drain_mode_t mode) {
    if (mode != DRAIN_COMPONENT_WITH_EOS &&
        mode != DRAIN_COMPONENT_NO_EOS &&
        mode != DRAIN_CHAIN) {
        return C2_BAD_VALUE;
    }
    std::lock_guard<std::mutex> lk(mLock);
    if (mState != State::RUNNING || mWorkerStop) return C2_BAD_STATE;
    if (mHwError) return C2_CORRUPTED;
    OPENC2_DEBUG("[%s] drain mode=%d pending=%zu inFlight=%zu",
                 mDesc.c2Name.c_str(), int(mode), mPendingWork.size(), mInFlightWork.size());
    if (mode == DRAIN_COMPONENT_WITH_EOS) {
        auto eosWork = std::make_unique<C2Work>();
        eosWork->input.flags = C2FrameData::FLAG_END_OF_STREAM;
        eosWork->worklets.emplace_back(new C2Worklet());
        mPendingWork.push_back(std::move(eosWork));
    } else if (!mPendingWork.empty() || !mInFlightWork.empty()) {
        mDrainNoEosPending = true;
    }
    notifyWorkerLocked();
    return C2_OK;
}

// --- V4L2 Poll Thread Callbacks ---

void OpenC2Encoder::onV4l2OutputDq(const V4l2DqBufEvent& ev) {
    std::list<std::unique_ptr<C2Work>> doneList;
    std::shared_ptr<Listener> listener;

    {
        std::lock_guard<std::mutex> lk(mLock);
        if (ev.index >= mOutputSlots.size()) return;
        auto& slot = mOutputSlots[ev.index];
        uint64_t frameIdx = slot.frameIndex;
        int64_t tsUs = slot.timestampUs;

        if (slot.importedHandle) {
            OpenC2Gralloc::Get().freeImportedBuffer(slot.importedHandle);
            slot.importedHandle = nullptr;
        }
        slot.heldC2Buf.reset();
        slot.inUseByDriver = false;

        // Release input C2Buffer from in-flight work on OUTPUT DQBUF (match frameIndex first).
        auto findInFlight = [&]() {
            for (auto it = mInFlightWork.begin(); it != mInFlightWork.end(); ++it) {
                if ((*it)->input.ordinal.frameIndex.peeku() == frameIdx) return it;
            }
            for (auto it = mInFlightWork.begin(); it != mInFlightWork.end(); ++it) {
                if (static_cast<int64_t>((*it)->input.ordinal.timestamp.peeku()) == tsUs) return it;
            }
            return mInFlightWork.end();
        };
        if (auto it = findInFlight(); it != mInFlightWork.end()) {
            (*it)->input.buffers.clear();
        }
        // Wake up workerLoop immediately so it can pump the next pending frame into this free slot
        notifyWorkerLocked();

        // If Venus rejected/dropped the input frame before encoding, complete its work immediately
        // so CCodec never hangs waiting for an output that will never arrive.
        const bool dropped = (ev.flags & (V4L2_BUF_FLAG_ERROR |
                                          V4L2_BUF_FLAG_DATA_CORRUPT |
                                          V4L2_BUF_FLAG_INPUT_UNSUPPORTED)) != 0;
        if (dropped && !mFlushing && !mWorkerStop && mState == State::RUNNING) {
            if (auto it = findInFlight(); it != mInFlightWork.end()) {
                auto w = std::move(*it);
                mInFlightWork.erase(it);
                if (w->worklets.empty()) w->worklets.emplace_back(std::make_unique<C2Worklet>());
                w->worklets.front()->output.ordinal = w->input.ordinal;
                w->worklets.front()->output.flags = C2FrameData::FLAG_DROP_FRAME;
                w->workletsProcessed = 1u;
                w->result = C2_OK;
                doneList.push_back(std::move(w));
                listener = mListener;
            }
        }
        if (mFlushing) mFlushCv.notify_all();
        notifyWorkerLocked();
    }

    if (!doneList.empty() && listener) {
        listener->onWorkDone_nb(shared_from_this(), std::move(doneList));
    }
}

void OpenC2Encoder::onV4l2CaptureDq(const V4l2DqBufEvent& ev) {
    std::list<std::unique_ptr<C2Work>> doneList;
    bool captureFailed = false;
    std::shared_ptr<Listener> listener;

    {
        std::unique_lock<std::mutex> lk(mLock);
        if (ev.index >= mCaptureSlots.size()) return;
        auto& slot = mCaptureSlots[ev.index];
        slot.inUseByDriver = false;

        // Detach secure block ownership (if secure mode) so workerLoop can replenish slot
        std::shared_ptr<C2LinearBlock> secureBlock;
        if (mDesc.isSecure) {
            secureBlock = std::move(slot.secureBlock);
            slot.dmabufFd = -1;
            slot.allocSize = 0;
        }

        if (mFlushing || mWorkerStop || mHwError || mState != State::RUNNING) {
            if (mFlushing) mFlushCv.notify_all();
            return;
        }

        const bool isCsd = (ev.flags & V4L2_BUF_FLAG_CODECCONFIG) != 0;
        const bool isSync = (ev.flags & V4L2_BUF_FLAG_KEYFRAME) != 0;
        const bool isPFrame = (ev.flags & V4L2_BUF_FLAG_PFRAME) != 0;
        const bool isBFrame = (ev.flags & V4L2_BUF_FLAG_BFRAME) != 0;
        const bool isEos = (ev.flags & (V4L2_BUF_FLAG_LAST | V4L2_BUF_FLAG_EOS)) != 0;

        const uint32_t dataOffset = ev.planes[0].dataOffset;
        const uint32_t rawBytesUsed = ev.planes[0].bytesused;
        const uint32_t payloadLen =
            (rawBytesUsed > dataOffset) ? (rawBytesUsed - dataOffset) : 0u;

        if (mDesc.isSecure) {
            // Secure encoder: never mmap or CPU-read CP_BITSTREAM buffers.
            if (isCsd && !isEos && payloadLen > 0 && secureBlock &&
                dataOffset + payloadLen <= secureBlock->capacity()) {
                // Deliver separate secure CSD without popping a real frame's C2Work.
                auto csdWork = std::make_unique<C2Work>();
                if (!mInFlightWork.empty()) {
                    csdWork->input.ordinal = mInFlightWork.front()->input.ordinal;
                }
                csdWork->worklets.emplace_back(new C2Worklet());
                auto& worklet = csdWork->worklets.front();
                worklet->output.ordinal = csdWork->input.ordinal;
                worklet->output.flags = !mInFlightWork.empty()
                        ? static_cast<C2FrameData::flags_t>(
                              C2FrameData::FLAG_CODEC_CONFIG | C2FrameData::FLAG_INCOMPLETE)
                        : C2FrameData::FLAG_CODEC_CONFIG;
                worklet->output.buffers.push_back(C2Buffer::CreateLinearBuffer(
                    secureBlock->share(dataOffset, payloadLen, C2Fence())));
                csdWork->workletsProcessed = 1u;
                csdWork->result = C2_OK;
                doneList.push_back(std::move(csdWork));
                listener = mListener;
            } else if (payloadLen > 0 || isEos) {
                std::unique_ptr<C2Work> work;
                if (!mInFlightWork.empty()) {
                    auto it = mInFlightWork.begin();
                    if (!isEos || mInFlightWork.size() > 1) {
                        for (auto cur = mInFlightWork.begin(); cur != mInFlightWork.end(); ++cur) {
                            if (static_cast<int64_t>((*cur)->input.ordinal.timestamp.peeku()) ==
                                ev.timestampUs) {
                                it = cur;
                                break;
                            }
                        }
                    }
                    work = std::move(*it);
                    mInFlightWork.erase(it);
                }

                if (work) {
                    if (work->worklets.empty()) work->worklets.emplace_back(new C2Worklet());
                    auto& worklet = work->worklets.front();
                    worklet->output.ordinal = work->input.ordinal;
                    uint32_t outFlags = 0;
                    if (isEos && !mDrainNoEosActive && mInFlightWork.empty()) {
                        outFlags |= C2FrameData::FLAG_END_OF_STREAM;
                    }
                    if (isCsd) outFlags |= C2FrameData::FLAG_CODEC_CONFIG;
                    worklet->output.flags = static_cast<C2FrameData::flags_t>(outFlags);

                    if (payloadLen > 0 && secureBlock &&
                        dataOffset + payloadLen <= secureBlock->capacity()) {
                        auto outBuf = C2Buffer::CreateLinearBuffer(
                            secureBlock->share(dataOffset, payloadLen, C2Fence()));
                        // Attach C2StreamPictureTypeInfo directly to C2Buffer::setInfo() so
                        // CCodecBufferChannel sets MediaCodec::BUFFER_FLAG_KEY_FRAME for MPEG4Writer.
                        if (isSync) {
                            outBuf->setInfo(std::make_shared<C2StreamPictureTypeInfo::output>(
                                0u, C2Config::SYNC_FRAME));
                        } else if (isBFrame) {
                            outBuf->setInfo(std::make_shared<C2StreamPictureTypeInfo::output>(
                                0u, C2Config::B_FRAME));
                        } else if (isPFrame) {
                            outBuf->setInfo(std::make_shared<C2StreamPictureTypeInfo::output>(
                                0u, C2Config::P_FRAME));
                        }
                        worklet->output.buffers.push_back(std::move(outBuf));
                    }
                    work->workletsProcessed = 1u;
                    work->result = C2_OK;
                    doneList.push_back(std::move(work));
                    listener = mListener;
                }
            }
            // Drain any orphaned in-flight works on EOS / EOS-free drain so CCodec never hangs
            if (isEos) {
                const bool wasNoEosDrain = mDrainNoEosActive;
                mDrainNoEosActive = false;
                while (!mInFlightWork.empty()) {
                    auto orphan = std::move(mInFlightWork.front());
                    mInFlightWork.pop_front();
                    bool lastOrphan = mInFlightWork.empty();
                    if (orphan->worklets.empty()) orphan->worklets.emplace_back(new C2Worklet());
                    orphan->worklets.front()->output.ordinal = orphan->input.ordinal;
                    orphan->worklets.front()->output.flags =
                        (lastOrphan && !wasNoEosDrain)
                            ? C2FrameData::FLAG_END_OF_STREAM
                            : C2FrameData::FLAG_DROP_FRAME;
                    orphan->workletsProcessed = 1u;
                    orphan->result = C2_OK;
                    doneList.push_back(std::move(orphan));
                    listener = mListener;
                }
                if (wasNoEosDrain) {
                    captureFailed = !mV4l2.sendStartCmd();
                }
            }
            notifyWorkerLocked();
        } else {
            const bool requeue = !isEos || mDrainNoEosActive;
            // Non-secure encoder path: invalidate cached bitstream before CPU read
            if (payloadLen > 0) {
                slot.bitstream.syncStart(/*forWrite=*/false);
            }
            const uint8_t* srcPtr =
                (slot.bitstream.vaddr && dataOffset + payloadLen <= slot.bitstream.size)
                    ? (static_cast<const uint8_t*>(slot.bitstream.vaddr) + dataOffset)
                    : nullptr;

            if (isCsd && !isEos && payloadLen > 0 && srcPtr) {
                mPendingCsd.insert(mPendingCsd.end(), srcPtr, srcPtr + payloadLen);
                slot.bitstream.syncEnd(/*forWrite=*/false);
                OPENC2_DEBUG("[%s] Stashed %u bytes of encoder CSD (total %zu)",
                      mDesc.c2Name.c_str(), payloadLen, mPendingCsd.size());
            } else if (payloadLen > 0 || isEos) {
                // If driver prepended SPS/PPS/VPS to first IDR without separate CSD buffer, extract it
                if (!mSentCsd && mPendingCsd.empty() && payloadLen > 0 && srcPtr) {
                    ExtractAnnexBCsd(mDesc.codecType, srcPtr, payloadLen, &mPendingCsd);
                }
                if (payloadLen > 0) {
                    slot.bitstream.syncEnd(/*forWrite=*/false);
                }

                std::unique_ptr<C2Work> work;
                bool heicIntermediateTile = false;
                if (!mInFlightWork.empty()) {
                    auto it = mInFlightWork.begin();
                    if (!isEos || mInFlightWork.size() > 1) {
                        for (auto cur = mInFlightWork.begin(); cur != mInFlightWork.end(); ++cur) {
                            if (static_cast<int64_t>((*cur)->input.ordinal.timestamp.peeku()) ==
                                ev.timestampUs) {
                                it = cur;
                                break;
                            }
                        }
                    }
                    if (mDesc.codecType == CodecType::HEIC && mHeicTilesPerFrame > 1u &&
                        payloadLen > 0 && !isEos &&
                        (mHeicTilesEmitted + 1u) < mHeicTilesPerFrame) {
                        // Emit intermediate HEIC grid tile as an incomplete work without
                        // retiring the input C2Work until the final tile arrives.
                        work = std::make_unique<C2Work>();
                        work->input.ordinal = (*it)->input.ordinal;
                        work->worklets.emplace_back(new C2Worklet());
                        heicIntermediateTile = true;
                        ++mHeicTilesEmitted;
                    } else {
                        work = std::move(*it);
                        mInFlightWork.erase(it);
                        mHeicTilesEmitted = 0u;
                    }
                }

                if (work) {
                    if (work->worklets.empty()) work->worklets.emplace_back(std::make_unique<C2Worklet>());
                    auto& worklet = work->worklets.front();
                    worklet->output.ordinal = work->input.ordinal;
                    uint32_t outFlags = heicIntermediateTile ? C2FrameData::FLAG_INCOMPLETE : 0u;
                    if (isEos && !mDrainNoEosActive && mInFlightWork.empty()) {
                        outFlags |= C2FrameData::FLAG_END_OF_STREAM;
                        mHasPendingNonEmptyEos = false;
                    } else if (!isEos && !heicIntermediateTile &&
                               (work->input.flags & C2FrameData::FLAG_END_OF_STREAM)) {
                        // Data frame arrived before trailing 0-byte LAST/EOS buffer; mark
                        // incomplete so the trailing EOS buffer completes this ordinal cleanly.
                        outFlags |= C2FrameData::FLAG_INCOMPLETE;
                        mHasPendingNonEmptyEos = true;
                        mPendingNonEmptyEosOrdinal = work->input.ordinal;
                    }
                    worklet->output.flags = static_cast<C2FrameData::flags_t>(outFlags);

                    // Guard memcpy with payloadLen > 0 and valid pointers.
                    // Fetch linear block unlocked so mLock is never held across allocator calls.
                    c2_status_t outResult = C2_OK;
                    if (payloadLen > 0 && srcPtr && ensureBlockPoolLocked()) {
                        auto pool = mBlockPool;
                        std::shared_ptr<C2LinearBlock> outBlock;
                        C2MemoryUsage usage(C2MemoryUsage::CPU_READ | C2MemoryUsage::CPU_WRITE);
                        // Bucket linear block size to 64 KB so BufferPool recycles blocks and
                        // C2AllocatorIon::mapUsage hits its LRU cache instead of churning per frame.
                        const uint32_t allocSize =
                                (payloadLen + kOutputBlockMask) & ~kOutputBlockMask;
                        const uint64_t flushEpoch = mFlushEpoch;
                        lk.unlock();
                        c2_status_t st = C2_OK;
                        for (int attempt = 0; attempt < kOutputFetchAttempts; ++attempt) {
                            st = pool->fetchLinearBlock(allocSize, usage, &outBlock);
                            if (st == C2_OK && outBlock) break;
                            if (st != C2_BLOCKING && st != C2_TIMED_OUT) break;
                            ::usleep(kOutputRetryDelayUs);
                        }
                        lk.lock();
                        if (mFlushing || flushEpoch != mFlushEpoch || mWorkerStop ||
                            mHwError || mState != State::RUNNING) {
                            OPENC2_DLOG(Enc, "[%s] captureDq aborted by flush/stop/error (epoch %llu->%llu)",
                                        mDesc.c2Name.c_str(),
                                        static_cast<unsigned long long>(flushEpoch),
                                        static_cast<unsigned long long>(mFlushEpoch));
                            if (mFlushing && !heicIntermediateTile && work) {
                                mInFlightWork.push_front(std::move(work));
                                mFlushCv.notify_all();
                                return;
                            }
                            if (!heicIntermediateTile && work && mListener) {
                                auto abortListener = mListener;
                                worklet->output.flags = C2FrameData::FLAG_DROP_FRAME;
                                work->workletsProcessed = 1u;
                                work->result = mHwError ? C2_CORRUPTED : C2_OK;
                                std::list<std::unique_ptr<C2Work>> abortList;
                                abortList.push_back(std::move(work));
                                lk.unlock();
                                abortListener->onWorkDone_nb(shared_from_this(), std::move(abortList));
                            }
                            return;
                        }
                        if (st == C2_OK && outBlock && ev.index < mCaptureSlots.size() &&
                            !mCaptureSlots[ev.index].inUseByDriver) {
                            const auto& curSlot = mCaptureSlots[ev.index];
                            if (curSlot.bitstream.vaddr &&
                                dataOffset + payloadLen <= curSlot.bitstream.size) {
                                curSlot.bitstream.syncStart(/*forWrite=*/false);
                                const uint8_t* safeSrc =
                                    static_cast<const uint8_t*>(curSlot.bitstream.vaddr) + dataOffset;
                                const bool effectiveSync =
                                    isSync || IsAnnexBKeyframe(mDesc.codecType, safeSrc, payloadLen);
                                C2WriteView view = outBlock->map().get();
                                if (view.error() == C2_OK && view.data() && view.size() >= payloadLen) {
                                    std::memcpy(view.data(), safeSrc, payloadLen);
                                    auto outBuf = C2Buffer::CreateLinearBuffer(
                                        outBlock->share(0, payloadLen, C2Fence()));
                                    // Attach C2StreamPictureTypeInfo to C2Buffer::setInfo() so
                                    // CCodecBufferChannel propagates BUFFER_FLAG_KEY_FRAME to MPEG4Writer.
                                    if (effectiveSync) {
                                        outBuf->setInfo(std::make_shared<C2StreamPictureTypeInfo::output>(
                                            0u, C2Config::SYNC_FRAME));
                                    } else if (isBFrame) {
                                        outBuf->setInfo(std::make_shared<C2StreamPictureTypeInfo::output>(
                                            0u, C2Config::B_FRAME));
                                    } else if (isPFrame) {
                                        outBuf->setInfo(std::make_shared<C2StreamPictureTypeInfo::output>(
                                            0u, C2Config::P_FRAME));
                                    }
                                    worklet->output.buffers.push_back(std::move(outBuf));
                                } else {
                                    outResult = C2_NO_MEMORY;
                                }
                                curSlot.bitstream.syncEnd(/*forWrite=*/false);
                            }
                        } else {
                            OPENC2_WARN("[%s] Encoder linear output block alloc failed (st=%d len=%u)",
                                  mDesc.c2Name.c_str(), st, payloadLen);
                            outResult = (st != C2_OK) ? st : C2_NO_MEMORY;
                        }
                    } else if (payloadLen > 0) {
                        outResult = C2_NO_MEMORY;
                    }

                    if (!mPendingCsd.empty()) {
                        std::unique_ptr<C2StreamInitDataInfo::output> csd =
                            C2StreamInitDataInfo::output::AllocUnique(mPendingCsd.size(), 0u);
                        if (csd) {
                            std::memcpy(csd->m.value, mPendingCsd.data(), mPendingCsd.size());
                            worklet->output.configUpdate.push_back(std::move(csd));
                            mSentCsd = true;
                        }
                        mPendingCsd.clear();
                    }

                    work->workletsProcessed = 1u;
                    work->result = outResult;
                    doneList.push_back(std::move(work));
                    listener = mListener;
                }

                // On EOS / EOS-free drain: drain any remaining orphaned in-flight works (e.g. RC-dropped frames)
                if (isEos) {
                    const bool wasNoEosDrain = mDrainNoEosActive;
                    mDrainNoEosActive = false;
                    bool deliveredEos = false;
                    while (!mInFlightWork.empty()) {
                        auto orphan = std::move(mInFlightWork.front());
                        mInFlightWork.pop_front();
                        bool isFinal = mInFlightWork.empty();
                        if (orphan->worklets.empty()) orphan->worklets.emplace_back(std::make_unique<C2Worklet>());
                        orphan->worklets.front()->output.ordinal = orphan->input.ordinal;
                        orphan->worklets.front()->output.flags =
                            (isFinal && !wasNoEosDrain)
                                ? C2FrameData::FLAG_END_OF_STREAM
                                : C2FrameData::FLAG_DROP_FRAME;
                        if (isFinal && !wasNoEosDrain) deliveredEos = true;
                        orphan->workletsProcessed = 1u;
                        orphan->result = C2_OK;
                        doneList.push_back(std::move(orphan));
                        listener = mListener;
                    }
                    if (!wasNoEosDrain && !deliveredEos && mHasPendingNonEmptyEos) {
                        mHasPendingNonEmptyEos = false;
                        auto eosW = std::make_unique<C2Work>();
                        eosW->input.ordinal = mPendingNonEmptyEosOrdinal;
                        eosW->worklets.emplace_back(std::make_unique<C2Worklet>());
                        eosW->worklets.front()->output.ordinal = mPendingNonEmptyEosOrdinal;
                        eosW->worklets.front()->output.flags = C2FrameData::FLAG_END_OF_STREAM;
                        eosW->workletsProcessed = 1u;
                        eosW->result = C2_OK;
                        doneList.push_back(std::move(eosW));
                        listener = mListener;
                    }
                    if (wasNoEosDrain) {
                        captureFailed = !mV4l2.sendStartCmd();
                        if (!captureFailed) notifyWorkerLocked();
                    }
                }
            }

            // Requeue after a normal frame or a successful drain without EOS.
            if (requeue && !captureFailed && mV4l2.isOpen() && !mFlushing && !mWorkerStop &&
                !mHwError && ev.index < mCaptureSlots.size()) {
                auto& current = mCaptureSlots[ev.index];
                if (!current.inUseByDriver && current.bitstream.valid()) {
                    current.inUseByDriver = mV4l2.qBufCapture(ev.index, current.bitstream.dmabufFd,
                            static_cast<uint32_t>(current.bitstream.size));
                    captureFailed = !current.inUseByDriver;
                }
            }
        }
    }

    if (!doneList.empty() && listener) {
        listener->onWorkDone_nb(shared_from_this(), std::move(doneList));
    }
    if (captureFailed) onV4l2FatalError(V4L2_EVENT_MSM_VIDC_SYS_ERROR);
}

void OpenC2Encoder::onV4l2FlushDone(uint32_t flushFlags) {
    std::lock_guard<std::mutex> lk(mLock);
    mFlushDoneMask |= flushFlags;
    mFlushCv.notify_all();
    notifyWorkerLocked();
}

void OpenC2Encoder::onV4l2FatalError(uint32_t eventType) {
    std::shared_ptr<Listener> listener;
    {
        std::lock_guard<std::mutex> lk(mLock);
        if (mHwError) return;
        OPENC2_ERROR("[%s] Fatal V4L2 encoder error event=0x%x", mDesc.c2Name.c_str(), eventType);
        mHwError = true;
        listener = mListener;
        mFlushCv.notify_all();
        notifyWorkerLocked();
    }
    if (listener) {
        const c2_status_t err =
            (eventType == V4L2_EVENT_MSM_VIDC_HW_OVERLOAD ||
             eventType == V4L2_EVENT_MSM_VIDC_MAX_CLIENTS)
                ? C2_NO_MEMORY
                : C2_CORRUPTED;
        listener->onError_nb(shared_from_this(), err);
    }
}

// --- Hardware Initialization & Configuration ---

void OpenC2Encoder::applyColorAspectsLocked(const C2ColorAspectsStruct& ca) {
#ifdef OPENC2_MAINLINE
    (void)ca;
    return;
#else
    if (mV4l2.isMainlineVenus()) {
        // Mainline qcom-venus receives colorimetry in v4l2_pix_format_mplane during S_FMT.
        return;
    }
    if (ca.primaries != C2Color::PRIMARIES_UNSPECIFIED) {
        mV4l2.setCtrl(V4L2_CID_MPEG_VIDC_VIDEO_COLOR_SPACE,
                      OpenC2ColorUtils::C2PrimariesToIso(ca.primaries));
    }
    if (ca.range != C2Color::RANGE_UNSPECIFIED) {
        mV4l2.setCtrl(V4L2_CID_MPEG_VIDC_VIDEO_FULL_RANGE,
                      ca.range == C2Color::RANGE_FULL ? 1 : 0);
    }
    if (ca.transfer != C2Color::TRANSFER_UNSPECIFIED) {
        mV4l2.setCtrl(V4L2_CID_MPEG_VIDC_VIDEO_TRANSFER_CHARS,
                      OpenC2ColorUtils::C2TransferToIso(ca.transfer));
    }
    if (ca.matrix != C2Color::MATRIX_UNSPECIFIED) {
        mV4l2.setCtrl(V4L2_CID_MPEG_VIDC_VIDEO_MATRIX_COEFFS,
                      OpenC2ColorUtils::C2MatrixToIso(ca.matrix));
    }
#endif
}

bool OpenC2Encoder::initV4l2Locked() {
    if (!mV4l2.open(mDesc.kind)) {
        return false;
    }

    if (mDesc.isSecure) {
        if (mV4l2.isMainlineVenus()) {
            OPENC2_ERROR("[%s] Mainline qcom-venus does not support secure sessions",
                         mDesc.c2Name.c_str());
            return false;
        }
#ifndef OPENC2_MAINLINE
        if (!mV4l2.setCtrl(V4L2_CID_MPEG_VIDC_VIDEO_SECURE, 1)) {
            OPENC2_ERROR("[%s] Failed to enable V4L2_CID_MPEG_VIDC_VIDEO_SECURE", mDesc.c2Name.c_str());
            return false;
        }
#endif
    }

    const uint32_t width = mIntfHelper->getWidth();
    const uint32_t height = mIntfHelper->getHeight();
    const float dynamicFps = mIntfHelper->getEncDynamicFrameRate();
    const float fps = dynamicFps > 0.0f ? dynamicFps : mIntfHelper->getFrameRate();
    const uint32_t bitrate = mIntfHelper->getBitrate();
    const uint32_t bitrateMode = mIntfHelper->getBitrateMode();
    const uint32_t iPeriod = mIntfHelper->getSyncFramePeriodFrames();
    const uint32_t codecFourcc = V4l2Device::CodecTypeToV4l2PixFmt(mDesc.codecType);

    // Set grid mode before negotiating formats and rates.
    mHeicTilesPerFrame = 1u;
    mHeicTilesEmitted = 0u;
    uint32_t capWidth = width;
    uint32_t capHeight = height;
#ifndef OPENC2_MAINLINE
    if (mDesc.codecType == CodecType::HEIC && !mV4l2.isMainlineVenus()) {
        if (!mV4l2.setCtrl(V4L2_CID_MPEG_VIDC_IMG_GRID_SIZE, 1)) {
            OPENC2_ERROR("[%s] Failed to enable HEIC grid mode", mDesc.c2Name.c_str());
            return false;
        }
        uint32_t tileW = 512u, tileH = 512u, cols = 1u, rows = 1u;
        mIntfHelper->getTileLayout(&tileW, &tileH, &cols, &rows);
        capWidth = tileW;
        capHeight = tileH;
        const uint32_t calcCols = (width + tileW - 1u) / tileW;
        const uint32_t calcRows = (height + tileH - 1u) / tileH;
        mHeicTilesPerFrame = std::max<uint32_t>(1u, calcCols * calcRows);
    }
#endif

    // 1. Configure compressed CAPTURE_MPLANE (bitstream output)
    struct v4l2_format capFmt {};
    if (!mV4l2.setFmt(V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, capWidth, capHeight, codecFourcc, &capFmt)) {
        return false;
    }
    if (!mV4l2.getFmt(V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, &capFmt) ||
        capFmt.fmt.pix_mp.plane_fmt[0].sizeimage == 0) {
        return false;
    }
    mCaptureBufSize = std::max<uint32_t>(256u * 1024u, capFmt.fmt.pix_mp.plane_fmt[0].sizeimage);

    // 2. Rate control, QP bounds, priority, operating rate
    // Venus requires V4L2_CID_MPEG_VIDEO_FRAME_RC_ENABLE = 1
    // for CQ mode as well as CBR/VBR.
    const HardwareCaps hwCaps = ProbeHardwareCaps(mDesc.kind, mDesc.codecType, mDesc.isSecure);
    mMinBitrate = std::max<uint32_t>(1u, hwCaps.minBitrate);
    mMaxBitrate = hwCaps.maxBitrate > 0 ? hwCaps.maxBitrate
                                        : static_cast<uint32_t>(std::numeric_limits<int32_t>::max());
    const bool codecSupportsCq =
        (mDesc.codecType == CodecType::HEVC || mDesc.codecType == CodecType::HEIC);
    const bool isMainline = mV4l2.isMainlineVenus();
    mUsesConstantQuality = !isMainline &&
                           (mDesc.isCqMode ||
                            (codecSupportsCq && bitrateMode == C2Config::BITRATE_IGNORE));
    mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_FRAME_RC_ENABLE, 1);
    const int32_t rateMode = C2BitrateModeToV4l2(
        bitrateMode, mIntfHelper->getEncBitrateModeExt(), mUsesConstantQuality, isMainline);
    if (!mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_BITRATE_MODE, rateMode)) {
        OPENC2_ERROR("[%s] Failed to set bitrate mode %d", mDesc.c2Name.c_str(), rateMode);
        return false;
    }
    if (isMainline) {
        const int32_t skipMode = (bitrateMode == C2Config::BITRATE_CONST_SKIP_ALLOWED)
                                     ? V4L2_MPEG_VIDEO_FRAME_SKIP_MODE_BUF_LIMIT
                                     : V4L2_MPEG_VIDEO_FRAME_SKIP_MODE_DISABLED;
        mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_FRAME_SKIP_MODE, skipMode);
    }
    if (mUsesConstantQuality) {
        const int32_t quality = static_cast<int32_t>(mIntfHelper->getQuality());
#ifdef OPENC2_MAINLINE
        const uint32_t cqCid = V4L2_CID_MPEG_VIDEO_CONSTANT_QUALITY;
#else
        const uint32_t cqCid = isMainline ? V4L2_CID_MPEG_VIDEO_CONSTANT_QUALITY
                                          : V4L2_CID_MPEG_VIDC_COMPRESSION_QUALITY;
#endif
        if (!mV4l2.setCtrl(cqCid, quality)) {
            OPENC2_ERROR("[%s] Failed to set compression quality %d", mDesc.c2Name.c_str(), quality);
            return false;
        }
    } else {
        const uint32_t clampedBr = std::clamp<uint32_t>(bitrate, mMinBitrate, mMaxBitrate);
        if (!mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_BITRATE, static_cast<int32_t>(clampedBr))) {
            OPENC2_ERROR("[%s] Failed to set initial bitrate %u", mDesc.c2Name.c_str(), clampedBr);
            return false;
        }
        if (isMainline) {
            // venc_ctrl_init() defaults bitrate_peak to 2 Mbps and sends it as
            // HFI_PROPERTY_CONFIG_VENC_MAX_BITRATE; raise it to match target bitrate.
            const uint32_t peakBr =
                (rateMode == kMainlineBitrateModeCbr)
                    ? clampedBr
                    : std::min<uint32_t>(mMaxBitrate,
                                         clampedBr <= (mMaxBitrate / 2u) ? (clampedBr * 2u)
                                                                         : mMaxBitrate);
            mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_BITRATE_PEAK, static_cast<int32_t>(peakBr));
        }
    }

    int32_t minI = 0, maxI = 0, minP = 0, maxP = 0, minB = 0, maxB = 0;
    if (mIntfHelper->getQpBounds(&minI, &maxI, &minP, &maxP, &minB, &maxB)) {
        const int32_t loI = std::clamp(minI, hwCaps.minQp, hwCaps.maxQp);
        const int32_t hiI = std::clamp(maxI, loI, hwCaps.maxQp);
        const int32_t loP = std::clamp(minP, hwCaps.minQp, hwCaps.maxQp);
        const int32_t hiP = std::clamp(maxP, loP, hwCaps.maxQp);
        const int32_t loB = std::clamp(minB, hwCaps.minQp, hwCaps.maxQp);
        const int32_t hiB = std::clamp(maxB, loB, hwCaps.maxQp);
        if (isMainline) {
            if (mDesc.codecType == CodecType::AVC) {
                mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_H264_MIN_QP, loI);
                mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_H264_MAX_QP, hiI);
            } else if (mDesc.codecType == CodecType::HEVC || mDesc.codecType == CodecType::HEIC) {
                mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_HEVC_MIN_QP, loI);
                mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_HEVC_MAX_QP, hiI);
            } else if (mDesc.codecType == CodecType::VP8) {
                mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_VPX_MIN_QP, loI);
                mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_VPX_MAX_QP, hiI);
            }
        } else {
            // Pack per-frame-type QP bounds as I | (P << 8) | (B << 16)
            // in V4L2_CID_MPEG_VIDEO_HEVC_MIN_QP / MAX_QP uniformly across codecs.
            const int32_t minPacked = loI | (loP << 8) | (loB << 16);
            const int32_t maxPacked = hiI | (hiP << 8) | (hiB << 16);
            mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_HEVC_MIN_QP, minPacked);
            mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_HEVC_MAX_QP, maxPacked);
        }
    }

    mLastOperatingRate = -1.0f;
    mLastComplexity = -1;
#ifndef OPENC2_MAINLINE
    if (!isMainline) {
        // Codec2 real-time priority: < 0 is realtime (V4L2 0), >= 0 is non-realtime (V4L2 1).
        mV4l2.setCtrl(V4L2_CID_MPEG_VIDC_VIDEO_PRIORITY, mIntfHelper->getPriority() < 0 ? 0 : 1);
        if (mIntfHelper->getLowLatency()) {
            // Configure encoder low-latency mode
            mV4l2.setCtrl(V4L2_CID_MPEG_VIDC_VIDEO_LOWLATENCY_MODE, V4L2_MPEG_MSM_VIDC_ENABLE);
        }
        if (hwCaps.hasOperatingRate) {
            const float rate = mIntfHelper->getOperatingRate();
            mLastOperatingRate = mV4l2.setOperatingRate(rate) ? rate : 0.0f;
        }
        mV4l2.getCtrl(V4L2_CID_MPEG_VIDC_VENC_COMPLEXITY, &mLastComplexity);
        const int32_t complexity = static_cast<int32_t>(mIntfHelper->getComplexity());
        if (mLastComplexity >= 0 && complexity != mLastComplexity &&
            mV4l2.setCtrl(V4L2_CID_MPEG_VIDC_VENC_COMPLEXITY, complexity)) {
            mLastComplexity = complexity;
        }
    }
#endif
    mLastBitrate = mUsesConstantQuality ? 0u : bitrate;

    // 3. GOP / P-frames, B-frames, temporal layering, headers
    uint32_t pFrames = 29u;
    if (iPeriod == UINT32_MAX) {
        pFrames = static_cast<uint32_t>(std::numeric_limits<int32_t>::max());
    } else if (iPeriod > 0) {
        pFrames = iPeriod - 1u;
    }
    const uint32_t profile = mIntfHelper->getProfile();
    const bool hasProfile = profile != C2Config::PROFILE_UNUSED;
    uint32_t bFrames = mIntfHelper->getLowLatency() ? 0u :
            std::min(mIntfHelper->getBFrames(), hwCaps.maxBFrames);
    if (mDesc.codecType == CodecType::VP8 || mDesc.codecType == CodecType::HEIC) {
        bFrames = 0;
    } else if (mDesc.codecType == CodecType::AVC &&
               (!hasProfile || profile == C2Config::PROFILE_AVC_BASELINE ||
                profile == C2Config::PROFILE_AVC_CONSTRAINED_BASELINE)) {
        bFrames = 0;
    }
    if (isMainline) {
        // Mainline venc_calc_bpframes() treats GOP_SIZE as total frames in [1, 65535]
        // (1 = all-I) and requires (gop_size - 1) % (bFrames + 1) == 0.
        uint32_t gopSize = (iPeriod == UINT32_MAX) ? 65535u
                                                   : std::clamp<uint32_t>(iPeriod, 1u, 65535u);
        if (bFrames > 0) {
            const uint32_t step = bFrames + 1u;
            gopSize = ((gopSize - 1u) / step) * step + 1u;
            if (gopSize <= 1u) bFrames = 0;
        }
        mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_GOP_SIZE, static_cast<int32_t>(gopSize));
    } else {
        mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_GOP_SIZE, static_cast<int32_t>(pFrames));
    }
    if (hwCaps.maxBFrames) {
        mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_B_FRAMES, static_cast<int32_t>(bFrames));
    }
    if (mDesc.codecType == CodecType::AVC || mDesc.codecType == CodecType::HEVC ||
        mDesc.codecType == CodecType::HEIC) {
        const uint32_t prependMode = mIntfHelper->getPrependHeaderMode();
        if (isMainline) {
            mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_HEADER_MODE,
                          (prependMode == C2Config::PREPEND_HEADER_TO_NONE)
                              ? V4L2_MPEG_VIDEO_HEADER_MODE_SEPARATE
                              : V4L2_MPEG_VIDEO_HEADER_MODE_JOINED_WITH_1ST_FRAME);
        } else {
            mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_PREPEND_SPSPPS_TO_IDR,
                          (prependMode == C2Config::PREPEND_HEADER_TO_NONE) ? 0 : 1);
        }
    }

    mVp8LtrCount = 0;

    // 4. Codec-specific profile / level / tier / entropy / loop filter / Hier-P/B / SAR / slice / LTR
    auto configureHierLayers = [&](uint32_t layers, uint32_t bLayers) {
        if (layers <= 1 || layers > hwCaps.maxHierPLayers) return;
        if (isMainline) {
            if (mDesc.codecType == CodecType::AVC) {
                mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_H264_HIERARCHICAL_CODING_TYPE,
                              V4L2_MPEG_VIDEO_H264_HIERARCHICAL_CODING_P);
                mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_H264_HIERARCHICAL_CODING_LAYER,
                              static_cast<int32_t>(layers));
                mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_H264_HIERARCHICAL_CODING, 1);
            }
            return;
        }
#ifndef OPENC2_MAINLINE
        // VIDC counts the base layer too. A maximum of one disables Hier-B
        // setup while the B coding type still selects the short intra-period
        // payload. Program the total before selecting that payload.
        const bool isHierB = mDesc.codecType == CodecType::HEVC &&
                             bLayers > 0 && bLayers < layers && bLayers <= hwCaps.maxHierBLayers;
        if (!mV4l2.setCtrl(V4L2_CID_MPEG_VIDC_VIDEO_HEVC_MAX_HIER_CODING_LAYER,
                           static_cast<int32_t>(layers))) {
            return;
        }
        if (isHierB) {
            mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_HEVC_HIER_CODING_TYPE,
                          V4L2_MPEG_VIDEO_HEVC_HIERARCHICAL_CODING_B);
        } else {
            const bool typeSet = mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_HEVC_HIER_CODING_TYPE,
                                               V4L2_MPEG_VIDEO_HEVC_HIERARCHICAL_CODING_P);
            const bool layersSet = mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_HEVC_HIER_CODING_LAYER,
                                                 static_cast<int32_t>(layers));
            if (mDesc.codecType == CodecType::VP8 && (!typeSet || !layersSet)) {
                // Undo partial setup before STREAMON. LTR is independent.
                if (layersSet) mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_HEVC_HIER_CODING_LAYER, 0);
                mV4l2.setCtrl(V4L2_CID_MPEG_VIDC_VIDEO_HEVC_MAX_HIER_CODING_LAYER, 0);
                return;
            }
        }
        const auto ratios = mIntfHelper->getTemporalLayerBitrateRatios();
        if (!ratios.empty() && bitrate > 0) {
            static constexpr uint32_t kLayerBrIds[6] = {
                V4L2_CID_MPEG_VIDEO_HEVC_HIER_CODING_L0_BR,
                V4L2_CID_MPEG_VIDEO_HEVC_HIER_CODING_L1_BR,
                V4L2_CID_MPEG_VIDEO_HEVC_HIER_CODING_L2_BR,
                V4L2_CID_MPEG_VIDEO_HEVC_HIER_CODING_L3_BR,
                V4L2_CID_MPEG_VIDEO_HEVC_HIER_CODING_L4_BR,
                V4L2_CID_MPEG_VIDEO_HEVC_HIER_CODING_L5_BR,
            };
            const size_t n = std::min<size_t>({size_t{6}, size_t{layers}, ratios.size()});
            float prevRatio = 0.0f;
            for (size_t i = 0; i < n; ++i) {
                const float curRatio = std::clamp(ratios[i], prevRatio, 1.0f);
                const float delta = curRatio - prevRatio;
                prevRatio = curRatio;
                const int32_t layerBps = static_cast<int32_t>(std::lround(delta * static_cast<double>(bitrate)));
                if (layerBps > 0) {
                    mV4l2.setCtrl(kLayerBrIds[i], layerBps);
                }
            }
        }
#endif
    };

    const uint32_t hierLayers = mIntfHelper->getTemporalLayerCount();
    const uint32_t hierBLayers = mIntfHelper->getTemporalBLayerCount();
    const uint32_t level = mIntfHelper->getLevel();
    if (mDesc.codecType == CodecType::AVC) {
        const int32_t v4l2Prof = hasProfile ? C2AvcProfileToV4l2(profile) : -1;
        if (hasProfile && !mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_H264_PROFILE, v4l2Prof)) return false;
        if (level != C2Config::LEVEL_UNUSED &&
            !mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_H264_LEVEL, C2AvcLevelToV4l2(level))) {
            return false;
        }
        bool isBaseline = (v4l2Prof == V4L2_MPEG_VIDEO_H264_PROFILE_BASELINE ||
                           v4l2Prof == V4L2_MPEG_VIDEO_H264_PROFILE_CONSTRAINED_BASELINE);
        const int32_t reqEntropy = mIntfHelper->getEncEntropyMode();
        const int32_t entropyMode = (reqEntropy == 0 || reqEntropy == 1)
                                        ? reqEntropy
                                        : (isBaseline ? V4L2_MPEG_VIDEO_H264_ENTROPY_MODE_CAVLC
                                                      : V4L2_MPEG_VIDEO_H264_ENTROPY_MODE_CABAC);
        if (hasProfile || reqEntropy == 0 || reqEntropy == 1) {
            mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_H264_ENTROPY_MODE, entropyMode);
        }
        if (v4l2Prof == V4L2_MPEG_VIDEO_H264_PROFILE_HIGH ||
            v4l2Prof == V4L2_MPEG_VIDEO_H264_PROFILE_CONSTRAINED_HIGH) {
            mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_H264_8X8_TRANSFORM, 1);
        }
        mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_H264_LOOP_FILTER_MODE,
                      V4L2_MPEG_VIDEO_H264_LOOP_FILTER_MODE_ENABLED);
        mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_H264_LOOP_FILTER_ALPHA, 0);
        mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_H264_LOOP_FILTER_BETA, 0);
#ifndef OPENC2_MAINLINE
        if (!isMainline) {
            mV4l2.setCtrl(V4L2_CID_MPEG_VIDC_VIDEO_VUI_TIMING_INFO, V4L2_MPEG_MSM_VIDC_ENABLE);
        }
#endif
        configureHierLayers(hierLayers, hierBLayers);
    } else if (mDesc.codecType == CodecType::HEVC || mDesc.codecType == CodecType::HEIC) {
        if (profile == C2Config::PROFILE_HEVC_MAIN_10 &&
            OpenC2VendorXML::Get().encDisable10BitHevc()) {
            OPENC2_ERROR("[%s] 10-bit HEVC profile (MAIN_10) disabled by vidc_enc_disable_10bit_hevc",
                  mDesc.c2Name.c_str());
            return false;
        }
        const int32_t v4l2HevcProf = hasProfile ? C2HevcProfileToV4l2(profile) : -1;
        if (hasProfile && !mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_HEVC_PROFILE, v4l2HevcProf)) {
            const char* name = "MAIN";
            if (profile == C2Config::PROFILE_HEVC_MAIN_10) {
                name = "MAIN_10";
            } else if (profile == C2Config::PROFILE_HEVC_MAIN_STILL) {
                name = "MAIN_STILL";
            }
            OPENC2_ERROR("[%s] VIDC rejected HEVC profile %s (value=%d)",
                  mDesc.c2Name.c_str(), name, v4l2HevcProf);
            return false;
        }
        if (level != C2Config::LEVEL_UNUSED) {
            int32_t hevcLvl, hevcTier;
            C2HevcLevelToV4l2(level, &hevcLvl, &hevcTier);
            if (!mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_HEVC_LEVEL, hevcLvl)) return false;
            if (hwCaps.hasHevcTier) {
                if (!mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_HEVC_TIER, hevcTier)) return false;
            } else if (hevcTier == V4L2_MPEG_VIDEO_HEVC_TIER_HIGH) {
                return false;
            }
        }
        if (mDesc.codecType != CodecType::HEIC) {
            configureHierLayers(hierLayers, hierBLayers);
        }
    } else if (mDesc.codecType == CodecType::VP8) {
        if (hasProfile) {
            const uint32_t index = profile - VendorProfileLevel::kVp8Profile0;
            if (index > V4L2_MPEG_VIDEO_VP8_PROFILE_3 ||
                !mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_VP8_PROFILE, static_cast<int32_t>(index))) {
                return false;
            }
        }
#ifndef OPENC2_MAINLINE
        if (!isMainline && level != C2Config::LEVEL_UNUSED) {
            const uint32_t version = level - VendorProfileLevel::kVp8Version0;
            if (version > V4L2_MPEG_VIDC_VIDEO_VP8_VERSION_3 - V4L2_MPEG_VIDC_VIDEO_VP8_VERSION_0 ||
                !mV4l2.setCtrl(V4L2_CID_MPEG_VIDC_VIDEO_VP8_PROFILE_LEVEL,
                               V4L2_MPEG_VIDC_VIDEO_VP8_VERSION_0 + static_cast<int32_t>(version))) {
                return false;
            }
        }
#endif
        configureHierLayers(hierLayers, hierBLayers);
        const uint32_t count = std::min(mIntfHelper->getLtrCount(), hwCaps.maxLtrCount);
#ifdef OPENC2_MAINLINE
        const uint32_t ltrCountCid = V4L2_CID_MPEG_VIDEO_LTR_COUNT;
#else
        const uint32_t ltrCountCid = isMainline ? V4L2_CID_MPEG_VIDEO_LTR_COUNT
                                                : V4L2_CID_MPEG_VIDC_VIDEO_LTRCOUNT;
#endif
        if (count && bitrateMode == C2Config::BITRATE_CONST &&
            mV4l2.setCtrl(ltrCountCid, count)) {
            mVp8LtrCount = count;
        }
    }

    // Optional initial QP per frame type (qti-ext-enc-initial-qp).
    // msm_venc uses V4L2_CID_MPEG_VIDEO_HEVC_I/P/B_FRAME_QP uniformly across codecs;
    // mainline qcom-venus uses codec-specific H264/HEVC controls.
    int32_t initQpI = 0, initQpP = 0, initQpB = 0;
    bool enQpI = false, enQpP = false, enQpB = false;
    if (mIntfHelper->getEncInitQp(&initQpI, &initQpP, &initQpB, &enQpI, &enQpP, &enQpB)) {
        // Mainline venc.c reads h264_i/p/b_qp for non-HEVC codecs (AVC and VP8).
        const bool useH264Qp = isMainline && (mDesc.codecType != CodecType::HEVC &&
                                              mDesc.codecType != CodecType::HEIC);
        if (enQpI) {
            mV4l2.setCtrl(useH264Qp ? V4L2_CID_MPEG_VIDEO_H264_I_FRAME_QP
                                    : V4L2_CID_MPEG_VIDEO_HEVC_I_FRAME_QP,
                          std::clamp(initQpI, hwCaps.minQp, hwCaps.maxQp));
        }
        if (enQpP) {
            mV4l2.setCtrl(useH264Qp ? V4L2_CID_MPEG_VIDEO_H264_P_FRAME_QP
                                    : V4L2_CID_MPEG_VIDEO_HEVC_P_FRAME_QP,
                          std::clamp(initQpP, hwCaps.minQp, hwCaps.maxQp));
        }
        if (enQpB && hwCaps.maxBFrames) {
            mV4l2.setCtrl(useH264Qp ? V4L2_CID_MPEG_VIDEO_H264_B_FRAME_QP
                                    : V4L2_CID_MPEG_VIDEO_HEVC_B_FRAME_QP,
                          std::clamp(initQpB, hwCaps.minQp, hwCaps.maxQp));
        }
    }

    // Optional multi-slice configuration (only when explicitly requested, matching venc_set_multislice_cfg)
    if (mDesc.codecType == CodecType::AVC || mDesc.codecType == CodecType::HEVC) {
        const uint32_t sliceBytes = mIntfHelper->getSliceSpacingBytes();
        const uint32_t sliceMb = mIntfHelper->getSliceSpacingMb();
        if (sliceBytes && hwCaps.maxSliceBytes >= hwCaps.minSliceBytes && hwCaps.maxSliceBytes) {
            if (mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_MULTI_SLICE_MODE,
                              V4L2_MPEG_VIDEO_MULTI_SLICE_MODE_MAX_BYTES)) {
                mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_MULTI_SLICE_MAX_BYTES,
                              static_cast<int32_t>(std::clamp(sliceBytes, hwCaps.minSliceBytes,
                                                              hwCaps.maxSliceBytes)));
            }
        } else if (sliceMb && hwCaps.maxSliceMB) {
            if (mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_MULTI_SLICE_MODE,
                              V4L2_MPEG_VIDEO_MULTI_SLICE_MODE_MAX_MB)) {
                mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_MULTI_SLICE_MAX_MB,
                              static_cast<int32_t>(std::min(sliceMb, hwCaps.maxSliceMB)));
            }
        }

        // Optional Long-Term Reference (LTR) frame count (matching venc_set_ltrcount)
        const uint32_t ltrCount = std::min(mIntfHelper->getLtrCount(), hwCaps.maxLtrCount);
        if (ltrCount > 0) {
#ifdef OPENC2_MAINLINE
            const uint32_t ltrCountCid = V4L2_CID_MPEG_VIDEO_LTR_COUNT;
#else
            const uint32_t ltrCountCid = isMainline ? V4L2_CID_MPEG_VIDEO_LTR_COUNT
                                                    : V4L2_CID_MPEG_VIDC_VIDEO_LTRCOUNT;
#endif
            mV4l2.setCtrl(ltrCountCid, static_cast<int32_t>(ltrCount));
        }

        // Optional VUI Sample Aspect Ratio (matching venc_set_aspectratio)
        uint32_t sarW = 0, sarH = 0;
        if (mIntfHelper->getPixelAspectRatio(&sarW, &sarH)) {
            mV4l2.setEncSarInfo(sarW, sarH);
        }
    }

    mLastHFlip = mLastVFlip = -1;
    mLastExternalBlur = -1;
    mEncCvpEnabled = false;
    mLastCvpSkipRatio = -1;
    mEncRoiEnabled = false;

    const auto setOptionalControl = [this](uint32_t id, int32_t value) {
        struct v4l2_queryctrl info {};
        return mV4l2.queryCtrl(id, &info) && !(info.flags & V4L2_CTRL_FLAG_DISABLED) &&
               value >= info.minimum && value <= info.maximum && mV4l2.setCtrl(id, value);
    };
    const int32_t vbvDelay = mIntfHelper->getEncVbvDelay();
    if (vbvDelay > 0) {
        setOptionalControl(V4L2_CID_MPEG_VIDEO_VBV_DELAY, vbvDelay);
    }
    const int32_t baseLayerPid = mIntfHelper->getEncBaseLayerPid();
    if (baseLayerPid > 0) {
#ifdef OPENC2_MAINLINE
        setOptionalControl(V4L2_CID_MPEG_VIDEO_BASELAYER_PRIORITY_ID, baseLayerPid);
#else
        setOptionalControl(isMainline ? V4L2_CID_MPEG_VIDEO_BASELAYER_PRIORITY_ID
                                      : V4L2_CID_MPEG_VIDC_VIDEO_BASELAYER_ID,
                           baseLayerPid);
#endif
    }

#ifndef OPENC2_MAINLINE
    if (!isMainline) {
        mV4l2.getCtrl(V4L2_CID_HFLIP, &mLastHFlip);
        mV4l2.getCtrl(V4L2_CID_VFLIP, &mLastVFlip);
        applyMirrorLocked();

        if (mIntfHelper->getEncNativeRecording() != 0) {
            setOptionalControl(V4L2_CID_MPEG_VIDC_VENC_NATIVE_RECORDER, 1);
        }
        const int32_t boost = mIntfHelper->getEncBitrateBoost();
        if (boost >= 0) setOptionalControl(V4L2_CID_MPEG_VIDC_VENC_BITRATE_BOOST, boost);
        const int32_t chromaQp = mIntfHelper->getEncChromaQpOffset();
        if (mDesc.codecType == CodecType::HEVC && chromaQp != INT32_MAX) {
            setOptionalControl(V4L2_CID_MPEG_VIDEO_H264_CHROMA_QP_INDEX_OFFSET, chromaQp);
        }
        const int32_t blur = mIntfHelper->getEncBlur();
        if (blur != 0 && IsValidBlur(blur, width, height) &&
            setOptionalControl(V4L2_CID_MPEG_VIDC_VIDEO_BLUR_DIMENSIONS, blur) && blur != 2) {
            mLastExternalBlur = blur;
        }

        // Superframe batching (qti-ext-enc-super-frame)
        const int32_t superFrame = mIntfHelper->getEncSuperFrame();
        if (superFrame > 0) {
            setOptionalControl(V4L2_CID_MPEG_VIDC_SUPERFRAME, superFrame);
        }

        // External CVP metadata & skip ratio (qti-ext-enc-info-metadata-cvp, qti-ext-enc-cvp-skipratio)
        const int32_t cvpMeta = mIntfHelper->getEncCvpMetadata();
        if (cvpMeta < 0) {
            setOptionalControl(V4L2_CID_MPEG_VIDC_VENC_CVP_DISABLE, 1);
        } else if (cvpMeta > 0) {
            setOptionalControl(V4L2_CID_MPEG_VIDC_VENC_CVP_DISABLE, 0);
            if (setOptionalControl(V4L2_CID_MPEG_VIDC_VIDEO_EXTRADATA, EXTRADATA_ENC_INPUT_CVP)) {
                mEncCvpEnabled = true;
            }
        }
        const int32_t cvpSkip = mIntfHelper->getEncCvpSkipRatio();
        if (cvpSkip > 0 && setOptionalControl(V4L2_CID_MPEG_VIDC_CVP_FRAME_RATE, cvpSkip)) {
            mLastCvpSkipRatio = cvpSkip;
        }

        // Per-frame ROI QP extradata (qti-ext-enc-roiinfo)
        const int32_t roiInfo = mIntfHelper->getEncRoiInfo();
        if (roiInfo != 0 && (mDesc.codecType == CodecType::AVC || mDesc.codecType == CodecType::HEVC)) {
            const int32_t roiType = (roiInfo == 2) ? V4L2_CID_MPEG_VIDC_VIDEO_ROI_TYPE_2BYTE
                                                   : V4L2_CID_MPEG_VIDC_VIDEO_ROI_TYPE_2BIT;
            if (setOptionalControl(V4L2_CID_MPEG_VIDC_VIDEO_ROI_TYPE, roiType) &&
                setOptionalControl(V4L2_CID_MPEG_VIDC_VIDEO_EXTRADATA, EXTRADATA_ENC_INPUT_ROI)) {
                mEncRoiEnabled = true;
            }
        }
    }
#endif

    // 5. Rotation & input crop
    if (!isMainline) {
        int32_t rot = mIntfHelper->getRotation();
        if (rot == OpenC2C2d::kRotate90 || rot == OpenC2C2d::kRotate180 ||
            rot == OpenC2C2d::kRotate270) {
            mV4l2.setCtrl(V4L2_CID_ROTATE, rot);
        }
    }
    uint32_t cl = 0, ct = 0, cw = 0, ch = 0;
    const bool hasCustomCrop = mIntfHelper->getInputCrop(&cl, &ct, &cw, &ch) &&
                               (cl > 0 || ct > 0 || cw < width || ch < height);
    if (!isMainline && hasCustomCrop) {
        mV4l2.setCrop(V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, cl, ct, cw, ch);
    }

    // VIDC applies intra refresh only to inter-coded CBR streams.
    const int32_t refresh = static_cast<int32_t>(mIntfHelper->getIntraRefreshPeriod());
    if (refresh > 0 && (rateMode != V4L2_MPEG_VIDEO_BITRATE_MODE_CBR ||
                        (!pFrames && !bFrames) ||
                        !mV4l2.setIntraRefreshPeriod(refresh, mIntfHelper->preferCyclicIntraRefresh()))) {
        mIntfHelper->updateIntraRefreshPeriod(0);
    }

    // 7. Platform tunables from system_properties.xml (gated by driver-probed control support)
#ifndef OPENC2_MAINLINE
    const auto& cfg = OpenC2VendorXML::Get();
    if (cfg.encBitrateSavings() > 0 && hwCaps.hasBitrateSavings) {
        mV4l2.setCtrl(V4L2_CID_MPEG_VIDC_VENC_BITRATE_SAVINGS, cfg.encBitrateSavings());
    }
    if (cfg.encCscCustomMatrix() && hwCaps.hasVpeCscCustomMatrix) {
        mV4l2.setCtrl(V4L2_CID_MPEG_VIDC_VIDEO_VPE_CSC_CUSTOM_MATRIX, 1);
    }
#endif

    // 8. Color aspects & HDR10 static metadata
    mEffectiveColorAspects = mIntfHelper->getColorAspects();
    applyColorAspectsLocked(mEffectiveColorAspects);
    C2HdrStaticMetadataStruct hdrIn {};
    if (mIntfHelper->getHdrStaticInput(&hdrIn)) {
        mV4l2.setEncHdrStaticInfo(hdrIn);
    }

    mLastFrameRate = mV4l2.setFrameRate(fps) ? fps : 0.0f;

    // On mainline qcom-venus, venc_queue_setup() calls venc_init_session() on the FIRST
    // REQBUFS, locking firmware stride (out_width/out_height) and crop (width/height).
    // Configure OUTPUT S_FMT + S_SELECTION(CROP) BEFORE REQBUFS(CAPTURE) so firmware
    // receives the real dimensions instead of the driver's default 1280x720.
    if (isMainline) {
        const V4l2Colorimetry vc = OpenC2ColorUtils::ToV4l2Colorimetry(mEffectiveColorAspects);
        if (!mV4l2.setFmt(V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, width, height,
                          V4L2_PIX_FMT_NV12, nullptr, &vc)) {
            return false;
        }
        if (hasCustomCrop) {
            (void)mV4l2.setCrop(V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, cl, ct, cw, ch);
        } else {
            (void)mV4l2.setCrop(V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, 0, 0, width, height);
        }
    }

    // 9. Request CAPTURE_MPLANE bitstream slots
    int32_t minCap = static_cast<int32_t>(kDefaultEncOutSlots);
    if (!isMainline) {
        mV4l2.getCtrl(V4L2_CID_MIN_BUFFERS_FOR_CAPTURE, &minCap);
    }
    uint32_t desiredCap = std::max<uint32_t>(kDefaultEncOutSlots, static_cast<uint32_t>(std::max<int32_t>(4, minCap)));
    uint32_t actualCap = 0;
    if (!mV4l2.reqBufs(V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, desiredCap, &actualCap) ||
        actualCap == 0) {
        return false;
    }
    mCaptureBufCount = actualCap;
    mCaptureSlots.resize(mCaptureBufCount);

    if (!mDesc.isSecure) {
        // Non-secure path: allocate system-heap cached buffers now, but defer
        // QBUF + STREAMON(CAPTURE) until ensureInputPortConfiguredLocked() when the
        // first real frame configures OUTPUT. This prevents kernel __vb2_queue_cancel
        // WARN_ON + undequeued CAPTURE buffer errors on EOS-only or start->stop sessions.
        for (uint32_t i = 0; i < mCaptureBufCount; ++i) {
            if (!mCaptureSlots[i].bitstream.alloc(mCaptureBufSize, /*cached=*/true, /*mapCpu=*/true)) {
                OPENC2_ERROR("[%s] Failed to allocate encoder output buffer %u", mDesc.c2Name.c_str(), i);
                return false;
            }
        }
    }
    // Secure path: capture blocks are fetched asynchronously via C2BlockPool (CP_BITSTREAM)
    // in workerLoop::pumpSecureCaptureSlotsLocked(), and STREAMON happens once slots are queued.

    V4l2PollCallbacks cbs {};
    cbs.onOutputDq = [this](const V4l2DqBufEvent& e) { onV4l2OutputDq(e); };
    cbs.onCaptureDq = [this](const V4l2DqBufEvent& e) { onV4l2CaptureDq(e); };
    cbs.onFlushDone = [this](uint32_t f) { onV4l2FlushDone(f); };
    cbs.onFatalError = [this](uint32_t ev) { onV4l2FatalError(ev); };
    return mV4l2.startPollThread(std::move(cbs), /*captureNumPlanes=*/1);
}

// YV12 stores V before U. The mapper exposes logical Y, U, V pointers
// independently, including any producer-specific offsets and row padding.
static bool convertYv12(const C2ConstGraphicBlock& block, uint32_t width, uint32_t height,
                        void* dst, uint32_t dstSize) {
    const auto out = yuvLayout(width, height, Packing::Venus);
    if (!dst || !out.bytes || dstSize < out.bytes || (width | height) & 1u) return false;
    const C2GraphicView view = block.map().get();
    if (view.error() != C2_OK || view.width() < width || view.height() < height) return false;
    const auto layout = view.layout();
    if (layout.type != C2PlanarLayout::TYPE_YUV || layout.numPlanes != 3) return false;
    const auto data = view.data();
    for (unsigned i = 0; i < 3; ++i) {
        const auto& plane = layout.planes[i];
        const unsigned sample = i == 0 ? 1 : 2;
        if (!data[i] || plane.colInc != 1 || plane.bitDepth != 8 ||
            plane.colSampling != sample || plane.rowSampling != sample ||
            plane.rowInc < static_cast<int32_t>(width / sample)) return false;
    }
    auto* y = static_cast<uint8_t*>(dst);
    auto* uv = y + out.uvOffset;
    for (uint32_t row = 0; row < height; ++row) {
        std::memcpy(y + row * out.stride, data[0] + row * layout.planes[0].rowInc, width);
    }
    for (uint32_t row = 0; row < height / 2; ++row) {
        const auto* u = data[1] + row * layout.planes[1].rowInc;
        const auto* v = data[2] + row * layout.planes[2].rowInc;
        for (uint32_t col = 0; col < width / 2; ++col) {
            uv[2 * col] = u[col];
            uv[2 * col + 1] = v[col];
        }
        uv += out.stride;
    }
    return true;
}

// Never CPU-map protected or compressed frames. VIDC still owns rotation.
static YuvLayout mirrorLayout(uint32_t fourcc, uint32_t width, uint32_t height) {
    switch (fourcc) {
        case V4L2_PIX_FMT_NV12:
        case V4L2_PIX_FMT_NV21:
            return yuvLayout(width, height, Packing::Venus);
#ifndef OPENC2_MAINLINE
        case V4L2_PIX_FMT_NV12_128:
            return nv12PortLayout(width, height, PixFmt::NV12_LINEAR_FLEX);
        case V4L2_PIX_FMT_NV12_512:
            return nv12PortLayout(width, height, PixFmt::HAL_NV12_HEIF);
#endif
        default:
            return {};
    }
}

static bool mirrorFrame(int fd, uint32_t size, uint32_t offset, const YuvLayout& layout,
                        uint32_t width, uint32_t height, uint32_t mask, OpenC2Alloc& dst) {
    if (!layout.bytes || layout.bytes > dst.size || offset > size ||
        layout.bytes > size - offset) return false;
    const size_t length = offset + layout.bytes;
    void* src = mmap(nullptr, length, PROT_READ, MAP_SHARED, fd, 0);
    if (src == MAP_FAILED) return false;
    bool ok = OpenC2Alloc::beginRead(fd);
    if (ok) {
        using Dir = OpenC2FastCV::FlipDir;
        const Dir dir = mask == 1 ? Dir::VERTICAL : mask == 2 ? Dir::HORIZONTAL : Dir::BOTH;
        dst.syncStart(true);
        ok = OpenC2FastCV::FlipNv12(static_cast<const uint8_t*>(src) + offset,
                                   layout.stride, layout.yRows, static_cast<uint8_t*>(dst.vaddr),
                                   layout.stride, layout.yRows, width, height, dir);
        dst.syncEnd(true);
        ok = OpenC2Alloc::endRead(fd) && ok;
    }
    munmap(src, length);
    return ok;
}

// Repack any 8-bit 4:2:0 YUV C2ConstGraphicBlock (NV12/NV21/I420/YV12 with arbitrary
// minigbm stride/slice-height) into Venus 128x32 NV12 + 4KB tail layout.
static bool repackYuvToVenusNv12(const C2ConstGraphicBlock& block, uint32_t width, uint32_t height,
                                 void* dst, uint32_t dstSize) {
    const auto out = yuvLayout(width, height, Packing::Venus);
    if (!dst || !out.bytes || dstSize < out.bytes || ((width | height) & 1u)) return false;
    const C2GraphicView view = block.map().get();
    if (view.error() != C2_OK || view.width() < width || view.height() < height) return false;
    const auto layout = view.layout();
    if (layout.type != C2PlanarLayout::TYPE_YUV || layout.numPlanes < 3) return false;
    const auto data = view.data();
    const auto& pY = layout.planes[C2PlanarLayout::PLANE_Y];
    const auto& pU = layout.planes[C2PlanarLayout::PLANE_U];
    const auto& pV = layout.planes[C2PlanarLayout::PLANE_V];
    if (!data[C2PlanarLayout::PLANE_Y] || !data[C2PlanarLayout::PLANE_U] ||
        !data[C2PlanarLayout::PLANE_V] || pY.colInc != 1 || pY.bitDepth != 8) {
        return false;
    }
    auto* dstY = static_cast<uint8_t*>(dst);
    for (uint32_t r = 0; r < height; ++r) {
        std::memcpy(dstY + static_cast<size_t>(r) * out.stride,
                    data[C2PlanarLayout::PLANE_Y] + static_cast<int64_t>(r) * pY.rowInc, width);
    }
    auto* dstUV = dstY + static_cast<size_t>(out.stride) * out.yRows;
    const uint32_t uvW = width / 2u;
    const uint32_t uvH = height / 2u;
    const bool semiPlanarNv12 = (pU.colInc == 2 && pV.colInc == 2 &&
                                 data[C2PlanarLayout::PLANE_V] == data[C2PlanarLayout::PLANE_U] + 1 &&
                                 pU.rowInc == pV.rowInc);
    for (uint32_t r = 0; r < uvH; ++r) {
        uint8_t* dRow = dstUV + static_cast<size_t>(r) * out.stride;
        if (semiPlanarNv12) {
            std::memcpy(dRow, data[C2PlanarLayout::PLANE_U] + static_cast<int64_t>(r) * pU.rowInc,
                        width);
        } else {
            const uint8_t* sU = data[C2PlanarLayout::PLANE_U] + static_cast<int64_t>(r) * pU.rowInc;
            const uint8_t* sV = data[C2PlanarLayout::PLANE_V] + static_cast<int64_t>(r) * pV.rowInc;
            for (uint32_t c = 0; c < uvW; ++c) {
                dRow[c * 2u] = sU[static_cast<int64_t>(c) * pU.colInc];
                dRow[c * 2u + 1u] = sV[static_cast<int64_t>(c) * pV.colInc];
            }
        }
    }
    return true;
}

// Imported encoder inputs bypass the decoder block pool. Validate their actual
// storage before QBUF, including buffers arriving after the first configuration.
static bool inputFits(const GraphicHandleInfo& info, uint32_t width, uint32_t height,
                      uint32_t fourcc, bool isMainline) {
    if (info.offset >= info.size || !width || !height ||
        (info.width && info.width < width) || (info.height && info.height < height)) {
        return false;
    }
    const uint32_t available = info.size - info.offset;
    const uint32_t srcStride = info.stride ? info.stride : info.width;
    if (info.format == PixFmt::HAL_YV12) {
        if (info.isSecure || info.isUbwc || ((width | height) & 1u)) return false;
        // Android YV12 has a 16-byte Y stride and two independently padded
        // chroma planes. Use the allocation height for the plane boundaries.
        const uint64_t stride = srcStride ? srcStride : ((uint64_t{width} + 15) & ~15ULL);
        const uint32_t rows = info.height ? info.height : height;
        if ((stride & 15u) || (rows & 1u)) return false;
        const uint64_t chromaStride = ((stride / 2) + 15) & ~15ULL;
        return stride + chromaStride <= available / rows;
    }
    if (NeedsC2dConversion(info)) {
        if (info.isSecure) return false;
        // RGBX shares the RGBA byte layout. Conversion ignores the fourth channel.
        const uint32_t fmt = info.isUbwc ? PixFmt::RGBA_UBWC : PixFmt::HAL_RGBA_8888;
        const auto bytes = c2dLayout(width, height, fmt, srcStride, info.height).bytes;
        return bytes && bytes <= available;
    }
    if (isMainline && (fourcc == V4L2_PIX_FMT_NV12 || fourcc == V4L2_PIX_FMT_NV21)) {
        // Mainline gralloc (minigbm) reports logical dimensions and may omit Venus's
        // 128x32 alignment or +4KB tail padding; non-matching buffers are repacked via C2GraphicView.
        return available >= (static_cast<uint64_t>(width) * height * 3u) / 2u;
    }
    Packing packing;
    switch (fourcc) {
        case V4L2_PIX_FMT_NV12:
        case V4L2_PIX_FMT_NV21:
            packing = Packing::Venus;
            break;
        case V4L2_PIX_FMT_UYVY: {
            const auto layout = c2dLayout(width, height, PixFmt::HAL_UYVY);
            return layout.bytes && layout.bytes <= available;
        }
        case V4L2_PIX_FMT_P010:
            packing = Packing::P010;
            break;
#ifndef OPENC2_MAINLINE
        case V4L2_PIX_FMT_NV12_128:
        case V4L2_PIX_FMT_NV12_512: {
            const auto layout = nv12PortLayout(width, height, info.format);
            return layout.bytes && layout.bytes <= available &&
                   (!info.width || info.width == layout.stride) &&
                   (!info.height || info.height == layout.yRows);
        }
        case V4L2_PIX_FMT_NV12_UBWC:
            packing = Packing::Ubwc;
            break;
        case V4L2_PIX_FMT_NV12_TP10_UBWC:
            packing = Packing::Tp10Ubwc;
            break;
        case V4L2_PIX_FMT_NV12_P010_UBWC:
            packing = Packing::P010Ubwc;
            break;
        case V4L2_PIX_FMT_SDE_Y_CBCR_H2V2_P010_VENUS:
            packing = Packing::P010;
            break;
#endif
        default:
            return true;  // Other formats retain their allocator contract.
    }
    // A large allocation can still have an incompatible pitch or UV offset.
    // FLEX dimensions describe one image, even when the handle contains a batch.
    // Validate the negotiated packing even for implementation-defined handles.
    if ((info.width && info.width != alignedWidth(width, packing)) ||
        (info.height && info.height != alignedHeight(height, packing))) {
        return false;
    }
    // Encoder input is progressive. Interlaced decoder allocation headroom
    // is not required on a gralloc producer's UBWC buffer.
    const auto bytes = packing == Packing::Ubwc
            ? ubwcReadbackLayout(width, height, false).bytes
            : calcSize(width, height, packing);
    return bytes && bytes <= available;
}

bool OpenC2Encoder::ensureInputPortConfiguredLocked(const GraphicHandleInfo& ginfo) {
    const uint32_t width = mIntfHelper->getWidth();
    const uint32_t height = mIntfHelper->getHeight();
    const bool isMainline = mV4l2.isMainlineVenus();
    const uint32_t srcStride = ginfo.stride ? ginfo.stride : ginfo.width;

    const auto inputFmt = V4l2Device::HalPixFmtToV4l2PixFmt(ginfo.format, ginfo.isUbwc);
    if (!inputFits(ginfo, width, height, inputFmt, isMainline)) {
        OPENC2_ERROR("Invalid encoder input layout %ux%u fmt=%#x size=%u", width, height,
              inputFmt, ginfo.size);
        return false;
    }
    const bool yv12 = ginfo.format == PixFmt::HAL_YV12;
    if (yv12 && mDesc.isSecure) return false;
    const bool needsMainlineRepack =
        isMainline && !yv12 && !NeedsC2dConversion(ginfo) && !ginfo.isSecure &&
        (ginfo.offset != 0 ||
         (srcStride != 0 && srcStride != alignedWidth(width, Packing::Venus)) ||
         (ginfo.height != 0 && ginfo.height != alignedHeight(height, Packing::Venus)) ||
         ginfo.size < calcSize(width, height, Packing::Venus) + 4096u);
    if (mInputConfigured) {
        if (mUsesYv12 != yv12 || mUsesYuvRepack != needsMainlineRepack) return false;
        if (mUsesC2d != NeedsC2dConversion(ginfo) ||
            (!mUsesC2d && !isMainline && inputFmt != mLastV4l2InFmt)) return false;
        // Reconfigure C2D surface parameters if UBWC flag or stride changes mid-stream
        if (mUsesC2d && mC2d.needsReconfig(width, height, srcStride, ginfo.flags, ginfo.height)) {
#ifdef OPENC2_MAINLINE
            const auto outMode = OpenC2C2d::OutputMode::NV12;
#else
            const auto outMode =
                (mLastV4l2InFmt == V4L2_PIX_FMT_NV12_512)
                    ? OpenC2C2d::OutputMode::Heif
                    : (mLastV4l2InFmt == V4L2_PIX_FMT_NV12
                           ? OpenC2C2d::OutputMode::NV12
                           : OpenC2C2d::OutputMode::NV12_UBWC);
#endif
            const bool fullRange = (mEffectiveColorAspects.range == C2Color::RANGE_FULL);
            if (!mC2d.configureRgbaToYuv(width, height, srcStride, ginfo.flags,
                                          outMode, fullRange, ginfo.height) ||
                mC2d.v4l2OutputPixFmt() != mLastV4l2InFmt) return false;
        }
        return true;
    }

    uint32_t v4l2InFmt = inputFmt;
    mUsesC2d = false;
    mUsesYv12 = yv12;
    mUsesYuvRepack = needsMainlineRepack;

    // Route all HAL_PIXEL_FORMAT_RGBA_8888 inputs (linear & UBWC) through C2D.
    if (NeedsC2dConversion(ginfo)) {
        if (mDesc.isSecure || ginfo.isSecure) {
            OPENC2_ERROR("[%s] Cannot run C2D RGBA conversion on secure session", mDesc.c2Name.c_str());
            return false;
        }
        if (mEffectiveColorAspects.primaries == C2Color::PRIMARIES_UNSPECIFIED) {
            mEffectiveColorAspects.primaries = C2Color::PRIMARIES_BT601_525;
            mEffectiveColorAspects.matrix = C2Color::MATRIX_BT601;
            if (mEffectiveColorAspects.range == C2Color::RANGE_UNSPECIFIED) {
                mEffectiveColorAspects.range = C2Color::RANGE_LIMITED;
            }
            if (mEffectiveColorAspects.transfer == C2Color::TRANSFER_UNSPECIFIED) {
                mEffectiveColorAspects.transfer = C2Color::TRANSFER_170M;
            }
            applyColorAspectsLocked(mEffectiveColorAspects);
        }
        const bool fullRange = (mEffectiveColorAspects.range == C2Color::RANGE_FULL);
        const bool use8BitLinear = isMainline || mSoftwareMirror ||
                (OpenC2VendorXML::Get().encLinearColorFormat() & 0x1) != 0;
        const auto prefMode = (mDesc.codecType == CodecType::HEIC)
                                  ? OpenC2C2d::OutputMode::Heif
                                  : (use8BitLinear ? OpenC2C2d::OutputMode::NV12
                                                   : OpenC2C2d::OutputMode::NV12_UBWC);
        if (!mC2d.configureRgbaToYuv(width, height, srcStride, ginfo.flags, prefMode, fullRange, ginfo.height)) {
            OPENC2_ERROR("[%s] C2D configuration failed for RGBA_8888 (ubwc=%d %ux%u stride=%u)",
                  mDesc.c2Name.c_str(), ginfo.isUbwc ? 1 : 0, width, height, srcStride);
            return false;
        }
        mUsesC2d = true;
        v4l2InFmt = mC2d.v4l2OutputPixFmt();
        if (mDesc.codecType == CodecType::HEVC || mDesc.codecType == CodecType::AVC) {
            mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_B_FRAMES, 0);
        }
    }

    if (isMainline) {
        // Mainline Linux qcom-venus encoder accepts NV12 only on OUTPUT_MPLANE,
        // aligns S_FMT dimensions to 128x32, and requires S_SELECTION(CROP) for actual size.
        v4l2InFmt = V4L2_PIX_FMT_NV12;
        const V4l2Colorimetry vc = OpenC2ColorUtils::ToV4l2Colorimetry(mEffectiveColorAspects);
        if (!mV4l2.setFmt(V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, width, height, v4l2InFmt,
                          nullptr, &vc)) {
            return false;
        }
        uint32_t cl = 0, ct = 0, cw = 0, ch = 0;
        if (mIntfHelper->getInputCrop(&cl, &ct, &cw, &ch) &&
            (cl > 0 || ct > 0 || cw < width || ch < height)) {
            (void)mV4l2.setCrop(V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, cl, ct, cw, ch);
        } else {
            (void)mV4l2.setCrop(V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, 0, 0, width, height);
        }
    } else if (!mV4l2.setFmt(V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, width, height, v4l2InFmt)) {
        if (mUsesC2d && v4l2InFmt != V4L2_PIX_FMT_NV12) {
            OPENC2_WARN("[%s] S_FMT(%s) failed; falling back to NV12",
                  mDesc.c2Name.c_str(), V4l2Device::V4l2PixFmtName(v4l2InFmt));
            v4l2InFmt = V4L2_PIX_FMT_NV12;
            if (!mC2d.configureRgbaToYuv(width, height, srcStride, ginfo.flags,
                                         OpenC2C2d::OutputMode::NV12,
                                         mEffectiveColorAspects.range == C2Color::RANGE_FULL,
                                         ginfo.height)) {
                return false;
            }
            if (!mV4l2.setFmt(V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, width, height, v4l2InFmt)) {
                return false;
            }
        } else {
            return false;
        }
    }

    int32_t minIn = static_cast<int32_t>(kDefaultEncInSlots);
    mV4l2.getCtrl(V4L2_CID_MIN_BUFFERS_FOR_OUTPUT, &minIn);
    uint32_t desiredIn = std::max<uint32_t>(kDefaultEncInSlots, static_cast<uint32_t>(std::max<int32_t>(4, minIn)));
    uint32_t actualIn = 0;
    if (!mV4l2.reqBufs(V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, desiredIn, &actualIn) ||
        actualIn == 0) {
        return false;
    }
    mOutputBufCount = actualIn;
    mOutputSlots.clear();
    mOutputSlots.resize(mOutputBufCount);

    struct v4l2_format outFmt {};
    if (!mV4l2.getFmt(V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, &outFmt)) return false;
    if (outFmt.fmt.pix_mp.num_planes < 1 || outFmt.fmt.pix_mp.num_planes > 2) return false;

    if (outFmt.fmt.pix_mp.pixelformat != v4l2InFmt) {
        OPENC2_ERROR("Encoder format changed during negotiation: %#x -> %#x",
              v4l2InFmt, outFmt.fmt.pix_mp.pixelformat);
        return false;
    }
    if (mUsesC2d || mUsesYv12 || mUsesYuvRepack) {
        const auto required = (mUsesYv12 || mUsesYuvRepack) ? calcSize(width, height, Packing::Venus)
                                                            : mC2d.outputBufSize();
        if (!required) return false;
        const uint32_t yuvSize = std::max<uint32_t>(
            required, outFmt.fmt.pix_mp.plane_fmt[0].sizeimage);
        const bool cached = mUsesYv12 || mUsesYuvRepack || !mC2d.isUsingGpuC2d();
        for (uint32_t i = 0; i < mOutputBufCount; ++i) {
            if (!mOutputSlots[i].c2dYuv.alloc(yuvSize, cached, /*mapCpu=*/true)) {
                OPENC2_ERROR("[%s] Failed to allocate C2D YUV buffer %u (size=%u)",
                      mDesc.c2Name.c_str(), i, yuvSize);
                return false;
            }
        }
    }

#ifndef OPENC2_MAINLINE
    if (outFmt.fmt.pix_mp.num_planes == 2) {
        const uint32_t extraSize = outFmt.fmt.pix_mp.plane_fmt[1].sizeimage;
        if (extraSize < sizeof(struct msm_vidc_extradata_header)) return false;
        for (auto& slot : mOutputSlots) {
            if (!slot.inputExtradata.alloc(extraSize)) {
                OPENC2_ERROR("[%s] Failed to allocate %u bytes for input extradata",
                      mDesc.c2Name.c_str(), extraSize);
                return false;
            }
        }
    }
#endif

    if (!mDesc.isSecure && !mCaptureStreamingStarted) {
        if (!queueAllNonSecureCaptureSlotsLocked() ||
            !mV4l2.streamOn(V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE)) {
            OPENC2_ERROR("[%s] Failed to start encoder CAPTURE stream", mDesc.c2Name.c_str());
            return false;
        }
        mCaptureStreamingStarted = true;
    }

    mInputSizeImage = outFmt.fmt.pix_mp.plane_fmt[0].sizeimage;
    mLastV4l2InFmt = v4l2InFmt;
    mInputConfigured = true;
    const uint64_t inUsage = (mIntf && mIntf->helper()) ? mIntf->helper()->getInputUsage() : 0u;
#ifdef OPENC2_MAINLINE
    const bool v4l2Ubwc = false;
#else
    const bool v4l2Ubwc = (v4l2InFmt == V4L2_PIX_FMT_NV12_UBWC ||
                           v4l2InFmt == V4L2_PIX_FMT_NV12_TP10_UBWC ||
                           v4l2InFmt == V4L2_PIX_FMT_NV12_P010_UBWC ||
                           v4l2InFmt == V4L2_PIX_FMT_RGBA8888_UBWC);
#endif
    OPENC2_INFO("[%s] Configured encoder input port: %ux%u halFmt=%s(0x%x) srcUbwc=%d inUsage=0x%llx c2d=%d(gpu=%d) -> v4l2Fmt=%s(0x%x) ubwc=%d slots=%u",
          mDesc.c2Name.c_str(), width, height,
          V4l2Device::HalPixFmtName(static_cast<uint32_t>(ginfo.format)), ginfo.format,
          ginfo.isUbwc ? 1 : 0,
          static_cast<unsigned long long>(inUsage),
          mUsesC2d ? 1 : 0, (mUsesC2d && mC2d.isUsingGpuC2d()) ? 1 : 0,
          V4l2Device::V4l2PixFmtName(v4l2InFmt), v4l2InFmt, v4l2Ubwc ? 1 : 0, mOutputBufCount);
    return true;
}

bool OpenC2Encoder::queueAllNonSecureCaptureSlotsLocked() {
    for (uint32_t i = 0; i < mCaptureSlots.size(); ++i) {
        auto& s = mCaptureSlots[i];
        if (!s.inUseByDriver && s.bitstream.valid()) {
            if (!mV4l2.qBufCapture(i, s.bitstream.dmabufFd,
                                   static_cast<uint32_t>(s.bitstream.size))) {
                return false;
            }
            s.inUseByDriver = true;
        }
    }
    return true;
}

c2_status_t OpenC2Encoder::pumpSecureCaptureSlotsLocked(std::unique_lock<std::mutex>& lk) {
    if (!mDesc.isSecure || mFlushing || mWorkerStop || !mV4l2.isOpen()) return C2_OK;
    if (!ensureBlockPoolLocked()) return C2_BAD_STATE;

    auto pool = mBlockPool;
    const uint32_t allocLen = mCaptureBufSize;
    C2MemoryUsage usage(C2MemoryUsage::READ_PROTECTED |
                        android::C2AndroidMemoryUsage::HW_CODEC_WRITE);

    for (uint32_t i = 0; i < mCaptureSlots.size(); ++i) {
        if (mFlushing || mWorkerStop || mHwError) return C2_OK;
        if (mCaptureSlots[i].inUseByDriver || mCaptureSlots[i].secureBlock) continue;

        const uint64_t flushEpoch = mFlushEpoch;
        lk.unlock();
        std::shared_ptr<C2LinearBlock> blk;
        C2Fence fetchFence;
        c2_status_t st = pool->fetchLinearBlock(allocLen, usage, &blk, &fetchFence);
        if (st == C2_OK && blk && !fetchFence.ready()) {
            st = fetchFence.wait(kFenceWaitNs);
        }
        lk.lock();

        if (mFlushing || flushEpoch != mFlushEpoch || pool != mBlockPool ||
            mWorkerStop || mHwError || mState != State::RUNNING ||
            i >= mCaptureSlots.size()) {
            return C2_OK;
        }
        if (mCaptureSlots[i].inUseByDriver || mCaptureSlots[i].secureBlock) continue;
        if (st != C2_OK || !blk) {
            return (st == C2_BLOCKING || st == C2_TIMED_OUT) ? C2_BLOCKING : C2_NO_MEMORY;
        }

        const C2Handle* h = blk->handle();
        int fd = (h && h->numFds > 0) ? h->data[0] : -1;
        if (fd < 0) {
            OPENC2_ERROR("[%s] Secure encoder linear block has invalid dmabuf fd", mDesc.c2Name.c_str());
            return C2_CORRUPTED;
        }

        auto& slot = mCaptureSlots[i];
        slot.secureBlock = std::move(blk);
        slot.dmabufFd = fd;
        slot.allocSize = std::max<uint32_t>(allocLen, slot.secureBlock->capacity());

        if (!mV4l2.qBufCapture(i, slot.dmabufFd, slot.allocSize)) {
            slot.secureBlock.reset();
            slot.dmabufFd = -1;
            slot.allocSize = 0;
            return C2_CORRUPTED;
        }
        slot.inUseByDriver = true;
        if (!mCaptureStreamingStarted) {
            if (!mV4l2.streamOn(V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE)) return C2_CORRUPTED;
            mCaptureStreamingStarted = true;
        }
    }
    return C2_OK;
}

void OpenC2Encoder::applyMirrorLocked() {
    // Mirror bitmask: bit 0 selects VFLIP and bit 1 selects HFLIP.
    const int32_t mirror = mIntfHelper->getEncMirror();
    const auto apply = [this](uint32_t id, int32_t requested, int32_t& applied) {
        if (applied >= 0 && applied != requested && mV4l2.setCtrl(id, requested)) {
            applied = requested;
        }
    };
    apply(V4L2_CID_VFLIP, mirror & 1, mLastVFlip);
    apply(V4L2_CID_HFLIP, (mirror >> 1) & 1, mLastHFlip);

    // Apply only axes that VIDC did not apply. This also cancels a stale
    // hardware flip if a dynamic request to turn it off was rejected.
    const int32_t active = (mLastVFlip > 0 ? 1 : 0) | (mLastHFlip > 0 ? 2 : 0);
    mSoftwareMirror = mirror ^ active;
}

void OpenC2Encoder::applyDynamicConfigsLocked() {
    if (!mV4l2.isOpen()) return;
    const bool isMainline = mV4l2.isMainlineVenus();
#ifndef OPENC2_MAINLINE
    if (!isMainline) {
        applyMirrorLocked();
        const int32_t blur = mIntfHelper->getEncBlur();
        if (mLastExternalBlur >= 0 && blur >= 2 && blur != mLastExternalBlur &&
            IsValidBlur(blur, mIntfHelper->getWidth(), mIntfHelper->getHeight()) &&
            mV4l2.setCtrl(V4L2_CID_MPEG_VIDC_VIDEO_BLUR_DIMENSIONS, blur)) {
            mLastExternalBlur = blur;
        }
        const int32_t cvpSkip = mIntfHelper->getEncCvpSkipRatio();
        if (mLastCvpSkipRatio >= 0 && cvpSkip > 0 && cvpSkip != mLastCvpSkipRatio &&
            mV4l2.setCtrl(V4L2_CID_MPEG_VIDC_CVP_FRAME_RATE, cvpSkip)) {
            mLastCvpSkipRatio = cvpSkip;
        }
    }
#endif
    const uint32_t br = mIntfHelper->getBitrate();
    if (!mUsesConstantQuality && br != mLastBitrate && br > 0) {
        const uint32_t clamped = std::clamp<uint32_t>(br, mMinBitrate, mMaxBitrate);
        if (mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_BITRATE, static_cast<int32_t>(clamped))) {
            mLastBitrate = br;
            if (isMainline) {
                const uint32_t peakBr =
                    std::min<uint32_t>(mMaxBitrate,
                                       clamped <= (mMaxBitrate / 2u) ? (clamped * 2u) : mMaxBitrate);
                mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_BITRATE_PEAK, static_cast<int32_t>(peakBr));
            }
        }
    }
    const float rate = mIntfHelper->getOperatingRate();
    if (!isMainline && mLastOperatingRate >= 0.0f && rate > 0.0f && rate != mLastOperatingRate &&
        mV4l2.setOperatingRate(rate)) {
        mLastOperatingRate = rate;
    }
    const float dynamicFps = mIntfHelper->getEncDynamicFrameRate();
    const float fps = dynamicFps > 0.0f ? dynamicFps : mIntfHelper->getFrameRate();
#ifndef OPENC2_MAINLINE
    if (!isMainline) {
        const int32_t complexity = static_cast<int32_t>(mIntfHelper->getComplexity());
        if (mLastComplexity >= 0 && complexity != mLastComplexity &&
            mV4l2.setCtrl(V4L2_CID_MPEG_VIDC_VENC_COMPLEXITY, complexity)) {
            mLastComplexity = complexity;
        }
    }
#endif
    if (fps > 0.0f && std::fabs(fps - mLastFrameRate) > 0.05f) {
        if (mV4l2.setFrameRate(fps)) {
            mLastFrameRate = fps;
        }
    }
    if (mDesc.codecType == CodecType::VP8) return;
    int32_t ltrIdx = -1;
#ifdef OPENC2_MAINLINE
    const uint32_t markCid = V4L2_CID_MPEG_VIDEO_FRAME_LTR_INDEX;
    const uint32_t useCid = V4L2_CID_MPEG_VIDEO_USE_LTR_FRAMES;
#else
    const uint32_t markCid = isMainline ? V4L2_CID_MPEG_VIDEO_FRAME_LTR_INDEX
                                        : V4L2_CID_MPEG_VIDC_VIDEO_MARKLTRFRAME;
    const uint32_t useCid = isMainline ? V4L2_CID_MPEG_VIDEO_USE_LTR_FRAMES
                                       : V4L2_CID_MPEG_VIDC_VIDEO_USELTRFRAME;
#endif
    if (mIntfHelper->getLtrMarkFrameAndClear(&ltrIdx)) {
        mV4l2.setCtrl(markCid, ltrIdx);
    }
    if (mIntfHelper->getLtrUseFrameAndClear(&ltrIdx)) {
        mV4l2.setCtrl(useCid, ltrIdx);
    }
}

void OpenC2Encoder::teardownV4l2Locked(std::unique_lock<std::mutex>&) {
    // Closing also releases kernel queue references when STREAMOFF fails.
    mV4l2.close();

    // Drop cached GPU mappings before releasing their backing allocations.
    mC2d.reset();
    for (auto& s : mOutputSlots) {
        if (s.importedHandle) {
            OpenC2Gralloc::Get().freeImportedBuffer(s.importedHandle);
            s.importedHandle = nullptr;
        }
        s.heldC2Buf.reset();
        s.c2dYuv.reset();
        s.mirrored.reset();
        s.inputExtradata.reset();
        s.inUseByDriver = false;
    }
    mOutputSlots.clear();
    mUsesC2d = false;
    mUsesYv12 = false;
    mEncRoiEnabled = false;
    mEncCvpEnabled = false;
    mLastCvpSkipRatio = -1;

    for (auto& s : mCaptureSlots) {
        s.bitstream.reset();
        s.secureBlock.reset();
        s.dmabufFd = -1;
        s.allocSize = 0;
        s.inUseByDriver = false;
    }
    mCaptureSlots.clear();

    mInputConfigured = false;
    mCaptureStreamingStarted = false;
    mDrainNoEosPending = false;
    mDrainNoEosActive = false;
    mHasPendingNonEmptyEos = false;
}

bool OpenC2Encoder::ensureBlockPoolLocked() {
    const C2BlockPool::local_id_t poolId = mIntfHelper->getOutputPoolId();
    if (mBlockPool && mBlockPoolId == poolId) {
        return true;
    }
    std::shared_ptr<C2BlockPool> newPool;
    c2_status_t st = android::GetCodec2BlockPool(poolId, shared_from_this(), &newPool);
    if (st != C2_OK || !newPool) {
        if (poolId != C2BlockPool::BASIC_LINEAR && poolId != 0) {
            if (mBlockPool) {
                OPENC2_WARN("[%s] Failed to switch encoder C2BlockPool (prev=%llu req=%llu st=%d); clearing stale pool",
                      mDesc.c2Name.c_str(),
                      static_cast<unsigned long long>(mBlockPoolId),
                      static_cast<unsigned long long>(poolId), st);
                mBlockPool.reset();
                mBlockPoolId = UINT64_MAX;
            }
            return false;
        }
        st = android::GetCodec2BlockPool(C2BlockPool::BASIC_LINEAR, shared_from_this(), &newPool);
        if (st != C2_OK || !newPool) return false;
        mBlockPoolId = C2BlockPool::BASIC_LINEAR;
    } else {
        mBlockPoolId = poolId;
    }
    mBlockPool = std::move(newPool);
    return true;
}

void OpenC2Encoder::workerLoop() {
    ::prctl(PR_SET_NAME, reinterpret_cast<unsigned long>("C2V4l2EncWork"), 0, 0, 0);
    OpenC2PerfController::setThreadBoost(true);
    std::unique_lock<std::mutex> lk(mLock);
    while (!mWorkerStop && !mHwError) {
        const uint64_t epochBefore = mWake.snapshotLocked();
        c2_status_t secCapSt = C2_OK;
        if (!mFlushing) {
            if (mDesc.isSecure && mInputConfigured) {
                secCapSt = pumpSecureCaptureSlotsLocked(lk);
                if (secCapSt != C2_OK && secCapSt != C2_BLOCKING && secCapSt != C2_TIMED_OUT) {
                    lk.unlock();
                    onV4l2FatalError(V4L2_EVENT_MSM_VIDC_SYS_ERROR);
                    return;
                }
            }
            if (!mDesc.isSecure || !mInputConfigured || mCaptureStreamingStarted) {
                pumpOutputLocked(lk);
            }
        }
        const int retryMs = ComputeOutputAllocRetryDelayMs(secCapSt, 0.0f, 0u, 0u);
        mWake.waitLocked(lk, epochBefore, retryMs, [&]() {
            return mWorkerStop || mHwError;
        });
    }
}

void OpenC2Encoder::pumpOutputLocked(std::unique_lock<std::mutex>& lk) {
    if (mHwError || mDrainNoEosActive) return;
    while (!mPendingWork.empty() && !mFlushing && !mWorkerStop && !mHwError && !mDrainNoEosActive) {
        const auto& frontWork = mPendingWork.front();
        const bool frontHasBuf =
            !frontWork->input.buffers.empty() && frontWork->input.buffers.front() != nullptr;
        if (mInputConfigured && frontHasBuf) {
            bool hasFreeSlot = false;
            for (const auto& s : mOutputSlots) {
                if (!s.inUseByDriver) {
                    hasFreeSlot = true;
                    break;
                }
            }
            if (!hasFreeSlot) return;
        }

        auto work = std::move(mPendingWork.front());
        mPendingWork.pop_front();

        if (!work->input.configUpdate.empty()) {
            std::vector<C2Param*> params;
            params.reserve(work->input.configUpdate.size());
            for (const auto& p : work->input.configUpdate) {
                if (p) params.push_back(p.get());
            }
            std::vector<std::unique_ptr<C2SettingResult>> failures;
            mIntfHelper->config(params, C2_MAY_BLOCK, &failures);
        }
        applyDynamicConfigsLocked();

        const bool isEos = (work->input.flags & C2FrameData::FLAG_END_OF_STREAM) != 0;
        const bool hasBuf = !work->input.buffers.empty() && work->input.buffers.front() != nullptr;

        if (!hasBuf) {
            if (isEos) {
                const bool canStopHw =
                    mInputConfigured && mV4l2.isStreaming(V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE);
                if (canStopHw) {
                    if (!mV4l2.sendStopCmd()) {
                        mPendingWork.push_front(std::move(work));
                        lk.unlock();
                        onV4l2FatalError(V4L2_EVENT_MSM_VIDC_SYS_ERROR);
                        lk.lock();
                        return;
                    }
                    mInFlightWork.push_back(std::move(work));
                } else {
                    if (work->worklets.empty()) work->worklets.emplace_back(new C2Worklet());
                    work->worklets.front()->output.ordinal = work->input.ordinal;
                    work->worklets.front()->output.flags = C2FrameData::FLAG_END_OF_STREAM;
                    work->workletsProcessed = 1u;
                    work->result = C2_OK;
                    auto listener = mListener;
                    std::list<std::unique_ptr<C2Work>> done;
                    done.push_back(std::move(work));
                    if (listener) {
                        lk.unlock();
                        listener->onWorkDone_nb(shared_from_this(), std::move(done));
                        lk.lock();
                    }
                }
            } else {
                // Complete non-EOS configUpdate-only / 0-buffer work immediately so CCodec
                // PipelineWatcher never stalls waiting on it.
                if (work->worklets.empty()) work->worklets.emplace_back(new C2Worklet());
                work->worklets.front()->output.ordinal = work->input.ordinal;
                work->workletsProcessed = 1u;
                work->result = C2_OK;
                auto listener = mListener;
                std::list<std::unique_ptr<C2Work>> done;
                done.push_back(std::move(work));
                if (listener) {
                    lk.unlock();
                    listener->onWorkDone_nb(shared_from_this(), std::move(done));
                    lk.lock();
                }
            }
            continue;
        }

        auto c2Buf = work->input.buffers.front();
        const auto& blocks = c2Buf->data().graphicBlocks();
        if (blocks.empty()) {
            if (work->worklets.empty()) work->worklets.emplace_back(new C2Worklet());
            work->worklets.front()->output.ordinal = work->input.ordinal;
            work->workletsProcessed = 1u;
            work->result = C2_BAD_VALUE;
            auto listener = mListener;
            std::list<std::unique_ptr<C2Work>> done;
            done.push_back(std::move(work));
            if (listener) {
                lk.unlock();
                listener->onWorkDone_nb(shared_from_this(), std::move(done));
                lk.lock();
            }
            continue;
        }

        GraphicHandleInfo ginfo {};
        native_handle_t* imported =
            OpenC2Gralloc::Get().importGraphicHandle(blocks.front().handle(), &ginfo);
        if (!imported) {
            OPENC2_ERROR("[%s] Failed to import encoder input graphic block", mDesc.c2Name.c_str());
            if (work->worklets.empty()) work->worklets.emplace_back(new C2Worklet());
            work->worklets.front()->output.ordinal = work->input.ordinal;
            work->workletsProcessed = 1u;
            work->result = C2_BAD_VALUE;
            auto listener = mListener;
            std::list<std::unique_ptr<C2Work>> done;
            done.push_back(std::move(work));
            if (listener) {
                lk.unlock();
                listener->onWorkDone_nb(shared_from_this(), std::move(done));
                lk.lock();
            }
            continue;
        }

#ifndef OPENC2_MAINLINE
        // Read optional gralloc COLOR_METADATA (Camera / HDR10 capture) before configuring input
        if (!mAppliedGrallocColor) {
            ColorMetaData qdColor {};
            if (OpenC2ColorUtils::ReadEncoderGrallocColorMetadata(imported, &qdColor)) {
                C2ColorAspectsStruct grallocCa {};
                bool hasHdr = false;
                C2HdrStaticMetadataStruct grallocHdr {};
                OpenC2ColorUtils::FromQdColorMetaData(qdColor, &grallocCa, &hasHdr, &grallocHdr);
                if (grallocCa.primaries != C2Color::PRIMARIES_UNSPECIFIED) {
                    mEffectiveColorAspects.primaries = grallocCa.primaries;
                }
                if (grallocCa.range != C2Color::RANGE_UNSPECIFIED) {
                    mEffectiveColorAspects.range = grallocCa.range;
                }
                if (grallocCa.transfer != C2Color::TRANSFER_UNSPECIFIED) {
                    mEffectiveColorAspects.transfer = grallocCa.transfer;
                }
                if (grallocCa.matrix != C2Color::MATRIX_UNSPECIFIED) {
                    mEffectiveColorAspects.matrix = grallocCa.matrix;
                }
                applyColorAspectsLocked(mEffectiveColorAspects);
                if (hasHdr) {
                    mV4l2.setEncHdrStaticInfo(grallocHdr);
                }
                mAppliedGrallocColor = true;
            }
        }
#endif

        if (!ensureInputPortConfiguredLocked(ginfo)) {
            OpenC2Gralloc::Get().freeImportedBuffer(imported);
            mHwError = true;
            auto listener = mListener;
            if (work->worklets.empty()) work->worklets.emplace_back(new C2Worklet());
            work->worklets.front()->output.ordinal = work->input.ordinal;
            work->workletsProcessed = 1u;
            work->result = C2_CORRUPTED;
            std::list<std::unique_ptr<C2Work>> done;
            done.push_back(std::move(work));
            if (listener) {
                lk.unlock();
                listener->onWorkDone_nb(shared_from_this(), std::move(done));
                listener->onError_nb(shared_from_this(), C2_CORRUPTED);
                lk.lock();
            }
            return;
        }

        // Pin Camera GraphicBuffer dmabuf inode to a fixed V4L2 slot when not using C2D
        uint64_t ino = 0;
        if (!mSoftwareMirror && !mUsesC2d && !mUsesYv12 && !mUsesYuvRepack && ginfo.fd >= 0) {
            struct stat st {};
            if (::fstat(ginfo.fd, &st) == 0) ino = static_cast<uint64_t>(st.st_ino);
        }
        uint32_t freeIdx = UINT32_MAX;
        if (ino != 0) {
            for (uint32_t i = 0; i < mOutputSlots.size(); ++i) {
                if (!mOutputSlots[i].inUseByDriver && mOutputSlots[i].assignedInode == ino) {
                    freeIdx = i;
                    break;
                }
            }
        }
        if (freeIdx == UINT32_MAX) {
            for (uint32_t i = 0; i < mOutputSlots.size(); ++i) {
                if (!mOutputSlots[i].inUseByDriver && mOutputSlots[i].assignedInode == 0) {
                    freeIdx = i;
                    break;
                }
            }
        }
        if (freeIdx == UINT32_MAX) {
            for (uint32_t i = 0; i < mOutputSlots.size(); ++i) {
                if (!mOutputSlots[i].inUseByDriver) {
                    freeIdx = i;
                    break;
                }
            }
        }
        if (freeIdx == UINT32_MAX) {
            // Put work back at front and wait for an input slot to finish
            OpenC2Gralloc::Get().freeImportedBuffer(imported);
            mPendingWork.push_front(std::move(work));
            return;
        }
        if (ino != 0) {
            mOutputSlots[freeIdx].assignedInode = ino;
        }

        int64_t tsUs = static_cast<int64_t>(work->input.ordinal.timestamp.peeku());
        if (tsUs == 0) {
            int64_t vtTsUs = 0;
            if (OpenC2ColorUtils::ReadEncoderGrallocVtTimestampUs(imported, &vtTsUs)) {
                tsUs = vtTsUs;
                work->input.ordinal.timestamp = static_cast<uint64_t>(vtTsUs);
            }
        }

        auto& slot = mOutputSlots[freeIdx];
        int qFd = ginfo.fd;
        uint32_t qLen = ginfo.size;
        const bool convert = mUsesC2d || mUsesYv12 || mUsesYuvRepack;
        const uint32_t mirror = mSoftwareMirror;
        const uint32_t offset = (convert || mirror) ? 0 : ginfo.offset;

        if (convert || mirror) {
            const auto width = mIntfHelper->getWidth();
            const auto height = mIntfHelper->getHeight();
            const auto layout = mirror ? mirrorLayout(mLastV4l2InFmt, width, height) : YuvLayout{};
            const auto required = std::max(layout.bytes, mInputSizeImage);
            if ((convert && !slot.c2dYuv.valid()) ||
                (mirror && (ginfo.isSecure || mDesc.isSecure || !layout.bytes ||
                            (!convert && ginfo.isUbwc) ||
                            (slot.mirrored.size < required && !slot.mirrored.alloc(required))))) {
                OPENC2_ERROR("[%s] Cannot prepare input slot %u for format %#x mirror %u",
                      mDesc.c2Name.c_str(), freeIdx, mLastV4l2InFmt, mirror);
                OpenC2Gralloc::Get().freeImportedBuffer(imported);
                if (work->worklets.empty()) work->worklets.emplace_back(new C2Worklet());
                work->worklets.front()->output.ordinal = work->input.ordinal;
                work->workletsProcessed = 1u;
                work->result = C2_CORRUPTED;
                auto listener = mListener;
                std::list<std::unique_ptr<C2Work>> done;
                done.push_back(std::move(work));
                if (listener) {
                    lk.unlock();
                    listener->onWorkDone_nb(shared_from_this(), std::move(done));
                    lk.lock();
                }
                continue;
            }
            // Reserve the slot and release the worker lock during conversion and mirroring.
            slot.inUseByDriver = true;
            const uint64_t flushEpoch = mFlushEpoch;
            auto& dst = slot.c2dYuv;
            const bool yv12 = mUsesYv12;
            const bool yuvRepack = mUsesYuvRepack;
            lk.unlock();
            bool conversionOk = true;
            if (convert) {
                dst.syncStart(true);
                conversionOk = yv12
                        ? convertYv12(blocks.front(), width, height, dst.vaddr, dst.size)
                        : (yuvRepack
                               ? repackYuvToVenusNv12(blocks.front(), width, height, dst.vaddr, dst.size)
                               : mC2d.convert(ginfo.fd, ginfo.size, dst.dmabufFd, dst.vaddr,
                                              dst.size, ginfo.offset));
                dst.syncEnd(true);
                qFd = dst.dmabufFd;
                qLen = dst.size;
            }
            if (conversionOk && mirror) {
                conversionOk = mirrorFrame(qFd, qLen, convert ? 0 : ginfo.offset, layout,
                                           width, height, mirror, slot.mirrored);
                qFd = slot.mirrored.dmabufFd;
                qLen = slot.mirrored.size;
            }
            lk.lock();

            // Release the source once conversion finishes
            OpenC2Gralloc::Get().freeImportedBuffer(imported);
            imported = nullptr;
            c2Buf.reset();

            if (mFlushing || flushEpoch != mFlushEpoch || mWorkerStop || mHwError ||
                freeIdx >= mOutputSlots.size()) {
                OPENC2_DLOG(Enc, "[%s] conversion aborted by flush/stop (slot=%u epoch %llu->%llu)",
                            mDesc.c2Name.c_str(), freeIdx,
                            static_cast<unsigned long long>(flushEpoch),
                            static_cast<unsigned long long>(mFlushEpoch));
                if ((mFlushing || flushEpoch == mFlushEpoch) && freeIdx < mOutputSlots.size()) {
                    mOutputSlots[freeIdx].inUseByDriver = false;
                }
                if (mFlushing) {
                    if (work) mPendingWork.push_front(std::move(work));
                    mFlushCv.notify_all();
                } else if (work && mListener) {
                    auto abortListener = mListener;
                    if (work->worklets.empty()) work->worklets.emplace_back(new C2Worklet());
                    work->worklets.front()->output.ordinal = work->input.ordinal;
                    work->worklets.front()->output.flags = C2FrameData::FLAG_DROP_FRAME;
                    work->workletsProcessed = 1u;
                    work->result = mHwError ? C2_CORRUPTED : C2_OK;
                    std::list<std::unique_ptr<C2Work>> abortList;
                    abortList.push_back(std::move(work));
                    lk.unlock();
                    abortListener->onWorkDone_nb(shared_from_this(), std::move(abortList));
                    lk.lock();
                }
                return;
            }
            if (!conversionOk) {
                OPENC2_ERROR("[%s] Input conversion failed for slot %u", mDesc.c2Name.c_str(), freeIdx);
                mOutputSlots[freeIdx].inUseByDriver = false;
                if (work->worklets.empty()) work->worklets.emplace_back(new C2Worklet());
                work->worklets.front()->output.ordinal = work->input.ordinal;
                work->workletsProcessed = 1u;
                work->result = C2_CORRUPTED;
                auto listener = mListener;
                std::list<std::unique_ptr<C2Work>> done;
                done.push_back(std::move(work));
                if (listener) {
                    lk.unlock();
                    listener->onWorkDone_nb(shared_from_this(), std::move(done));
                    lk.lock();
                }
                continue;
            }
        }

        auto& finalSlot = mOutputSlots[freeIdx];
        finalSlot.importedHandle = imported;
        finalSlot.heldC2Buf = std::move(c2Buf);
        finalSlot.frameIndex = work->input.ordinal.frameIndex.peeku();
        finalSlot.timestampUs = tsUs;
        finalSlot.inUseByDriver = true;

        uint32_t v4l2Flags = 0u;
        if (!mV4l2.isMainlineVenus()) {
            if (isEos) v4l2Flags |= V4L2_BUF_FLAG_EOS;
            if (mDesc.codecType == CodecType::HEIC) {
                v4l2Flags |= V4L2_BUF_FLAG_PERF_MODE;
            }
#ifndef OPENC2_MAINLINE
            if (mEncCvpEnabled && mIntfHelper->getEncCvpMetadata() == 0) {
                v4l2Flags |= V4L2_BUF_FLAG_CVPMETADATA_SKIP;
            }
#endif
        }
        int extraFd = -1;
        uint32_t extraPayloadLen = 0;
        uint32_t extraAllocLen = 0;
        if (finalSlot.inputExtradata.valid()) {
            EncoderInputExtradata edIn {};
            const int32_t roiInfo = mIntfHelper->getEncRoiInfo();
            if (mEncRoiEnabled && roiInfo != 0) {
                edIn.hasRoi = true;
                edIn.roiUpperQpOffset = 6;
                edIn.roiLowerQpOffset = -6;
                const uint32_t mbW = (mIntfHelper->getWidth() + 15u) / 16u;
                const uint32_t mbH = (mIntfHelper->getHeight() + 15u) / 16u;
                const size_t mbCount = static_cast<size_t>(mbW) * mbH;
                const size_t mapBytes = (roiInfo == 2) ? (mbCount * 2u) : ((mbCount + 3u) / 4u);
                if (mapBytes > 0 && mapBytes <= 16384u) {
                    edIn.roiQpMap.assign(mapBytes, 0u);
                }
            }
            if (mIntfHelper->getEncHdr10PlusInput(&edIn.hdr10Plus)) {
                edIn.hasHdr10Plus = true;
            }
#ifndef OPENC2_MAINLINE
            if (mEncCvpEnabled && imported) {
                uint32_t capFpsQ16 = 0, cvpFpsQ16 = 0;
                if (OpenC2ColorUtils::ReadEncoderGrallocCvpMetadata(
                        imported, &edIn.cvpPayload, &capFpsQ16, &cvpFpsQ16)) {
                    edIn.hasCvp = true;
                    if (capFpsQ16 > 0) {
                        mV4l2.setCtrl(V4L2_CID_MPEG_VIDC_CAPTURE_FRAME_RATE,
                                      static_cast<int32_t>(capFpsQ16));
                    }
                    if (cvpFpsQ16 > 0) {
                        mV4l2.setCtrl(V4L2_CID_MPEG_VIDC_CVP_FRAME_RATE,
                                      static_cast<int32_t>(cvpFpsQ16));
                    }
                }
            }
#endif
            finalSlot.inputExtradata.syncStart(/*forWrite=*/true);
            const size_t written = V4l2Device::BuildEncoderInputExtradata(
                edIn, finalSlot.inputExtradata.vaddr, finalSlot.inputExtradata.size);
            finalSlot.inputExtradata.syncEnd(/*forWrite=*/true);
            if (written > 0) {
                extraFd = finalSlot.inputExtradata.dmabufFd;
                extraPayloadLen = static_cast<uint32_t>(written);
            }
            extraAllocLen = static_cast<uint32_t>(finalSlot.inputExtradata.size);
        }
        const uint32_t encTag1 = static_cast<uint32_t>(work->input.ordinal.frameIndex.peeku() + 1u);
        mInFlightWork.push_back(std::move(work));

        if (mDesc.codecType == CodecType::VP8) {
            // Mark selects a slot, use selects a mask of previously marked slots.
            int32_t value;
            const bool active = mVp8LtrCount && mV4l2.isStreaming(V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE);
#ifdef OPENC2_MAINLINE
            const uint32_t markCid = V4L2_CID_MPEG_VIDEO_FRAME_LTR_INDEX;
            const uint32_t useCid = V4L2_CID_MPEG_VIDEO_USE_LTR_FRAMES;
#else
            const uint32_t markCid = mV4l2.isMainlineVenus()
                                         ? V4L2_CID_MPEG_VIDEO_FRAME_LTR_INDEX
                                         : V4L2_CID_MPEG_VIDC_VIDEO_MARKLTRFRAME;
            const uint32_t useCid = mV4l2.isMainlineVenus()
                                        ? V4L2_CID_MPEG_VIDEO_USE_LTR_FRAMES
                                        : V4L2_CID_MPEG_VIDC_VIDEO_USELTRFRAME;
#endif
            if (mIntfHelper->getLtrMarkFrameAndClear(&value) && active &&
                static_cast<uint32_t>(value) < mVp8LtrCount) {
                mV4l2.setCtrl(markCid, value);
            }
            if (mIntfHelper->getLtrUseFrameAndClear(&value) && active &&
                static_cast<uint32_t>(value) < (1u << mVp8LtrCount)) {
                mV4l2.setCtrl(useCid, value);
            }
        }
        // Consume a sync request only when a real input is ready for QBUF.
        const bool forceSync = mIntfHelper->getSyncFrameRequestAndClear();
        bool qOk = !forceSync || mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_FORCE_KEY_FRAME, 1);
        if (qOk) {
            qOk = mV4l2.qBufOutput(freeIdx, qFd, offset, qLen - offset, qLen, tsUs, v4l2Flags,
                                   encTag1, extraFd, extraPayloadLen, extraAllocLen);
        } else {
            OPENC2_ERROR("[%s] Failed to request a keyframe at %lld us",
                  mDesc.c2Name.c_str(), static_cast<long long>(tsUs));
        }
        if (qOk && !mV4l2.isStreaming(V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE)) {
            if (!mV4l2.streamOn(V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE)) {
                // Buffer is already queued in kernel VB2; do not release slot/dmabuf here.
                lk.unlock();
                onV4l2FatalError(V4L2_EVENT_MSM_VIDC_SYS_ERROR);
                lk.lock();
                return;
            }
        }
        if (qOk && isEos && mV4l2.isMainlineVenus()) {
            (void)mV4l2.sendStopCmd();
        }

        // The first secure input configures the port. Prime CAPTURE before
        // processing another input or STOP, even if no more work arrives.
        if (mDesc.isSecure && !mCaptureStreamingStarted) {
            OPENC2_DEBUG("[%s] Prime secure CAPTURE after input queued=%d", mDesc.c2Name.c_str(), qOk);
            notifyWorkerLocked();
            if (qOk) return;
        }
        if (!qOk) {
            std::unique_ptr<C2Work> failedWork;
            if (!mInFlightWork.empty()) {
                failedWork = std::move(mInFlightWork.back());
                mInFlightWork.pop_back();
            }
            if (finalSlot.importedHandle) {
                OpenC2Gralloc::Get().freeImportedBuffer(finalSlot.importedHandle);
                finalSlot.importedHandle = nullptr;
            }
            finalSlot.heldC2Buf.reset();
            finalSlot.inUseByDriver = false;

            if (failedWork && mListener) {
                if (failedWork->worklets.empty()) failedWork->worklets.emplace_back(new C2Worklet());
                failedWork->worklets.front()->output.ordinal = failedWork->input.ordinal;
                failedWork->workletsProcessed = 1u;
                failedWork->result = C2_CORRUPTED;
                auto listener = mListener;
                std::list<std::unique_ptr<C2Work>> done;
                done.push_back(std::move(failedWork));
                lk.unlock();
                listener->onWorkDone_nb(shared_from_this(), std::move(done));
                lk.lock();
            }
        }
    }

    if (mPendingWork.empty() && mDrainNoEosPending && !mFlushing && !mWorkerStop) {
        if (!mInFlightWork.empty() && mInputConfigured &&
            mV4l2.isStreaming(V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE)) {
            if (!mV4l2.sendStopCmd()) {
                lk.unlock();
                onV4l2FatalError(V4L2_EVENT_MSM_VIDC_SYS_ERROR);
                lk.lock();
                return;
            }
            mDrainNoEosActive = true;
        }
        mDrainNoEosPending = false;
    }
}

}  // namespace openc2
