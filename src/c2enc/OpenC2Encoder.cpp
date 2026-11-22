/*
 * Copyright (C) 2026 Aman <duckyduckg65@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND.
 * See LICENSE for the full license text.
 */

#define LOG_TAG "OpenC2Encoder"

#include "OpenC2Encoder.h"

#include <C2Buffer.h>
#include <C2Config.h>
#include <C2PlatformSupport.h>
#include <log/log.h>
#include <sys/prctl.h>
#include <sys/stat.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>

#include "OpenC2Caps.h"
#include "OpenC2ColorUtils.h"
#include "OpenC2Gralloc.h"
#include "OpenC2PlatformConfig.h"

namespace openc2 {

namespace {

static constexpr uint32_t kDefaultEncInSlots = 8;
static constexpr uint32_t kDefaultEncOutSlots = 8;
static constexpr int kFlushTimeoutMs = 2000;

static bool IsValidBlur(int32_t value, uint32_t width, uint32_t height) {
    if (value >= 0 && value <= 2) return true;
    if (value < 0) return false;
    const uint32_t w = static_cast<uint32_t>(value) >> 16;
    const uint32_t h = static_cast<uint32_t>(value) & 0xffff;
    return w > 0 && h > 0 && w <= width && h <= height;
}

static int32_t C2BitrateModeToV4l2(uint32_t mode, bool isCq) {
    if (isCq) {
        return V4L2_MPEG_VIDEO_BITRATE_MODE_CQ;
    }
    switch (mode) {
        case C2Config::BITRATE_CONST:
            return V4L2_MPEG_VIDEO_BITRATE_MODE_CBR;
        case C2Config::BITRATE_VARIABLE:
        default:
            return V4L2_MPEG_VIDEO_BITRATE_MODE_VBR;
    }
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
        case C2Config::LEVEL_AVC_1:   return V4L2_MPEG_VIDEO_H264_LEVEL_1_0;
        case C2Config::LEVEL_AVC_1B:  return V4L2_MPEG_VIDEO_H264_LEVEL_1B;
        case C2Config::LEVEL_AVC_1_1: return V4L2_MPEG_VIDEO_H264_LEVEL_1_1;
        case C2Config::LEVEL_AVC_1_2: return V4L2_MPEG_VIDEO_H264_LEVEL_1_2;
        case C2Config::LEVEL_AVC_1_3: return V4L2_MPEG_VIDEO_H264_LEVEL_1_3;
        case C2Config::LEVEL_AVC_2:   return V4L2_MPEG_VIDEO_H264_LEVEL_2_0;
        case C2Config::LEVEL_AVC_2_1: return V4L2_MPEG_VIDEO_H264_LEVEL_2_1;
        case C2Config::LEVEL_AVC_2_2: return V4L2_MPEG_VIDEO_H264_LEVEL_2_2;
        case C2Config::LEVEL_AVC_3:   return V4L2_MPEG_VIDEO_H264_LEVEL_3_0;
        case C2Config::LEVEL_AVC_3_1: return V4L2_MPEG_VIDEO_H264_LEVEL_3_1;
        case C2Config::LEVEL_AVC_3_2: return V4L2_MPEG_VIDEO_H264_LEVEL_3_2;
        case C2Config::LEVEL_AVC_4:   return V4L2_MPEG_VIDEO_H264_LEVEL_4_0;
        case C2Config::LEVEL_AVC_4_1: return V4L2_MPEG_VIDEO_H264_LEVEL_4_1;
        case C2Config::LEVEL_AVC_4_2: return V4L2_MPEG_VIDEO_H264_LEVEL_4_2;
        case C2Config::LEVEL_AVC_5:   return V4L2_MPEG_VIDEO_H264_LEVEL_5_0;
        case C2Config::LEVEL_AVC_5_1: return V4L2_MPEG_VIDEO_H264_LEVEL_5_1;
        case C2Config::LEVEL_AVC_5_2: return V4L2_MPEG_VIDEO_H264_LEVEL_5_2;
        case C2Config::LEVEL_AVC_6:   return V4L2_MPEG_VIDEO_H264_LEVEL_6_0;
        case C2Config::LEVEL_AVC_6_1: return V4L2_MPEG_VIDEO_H264_LEVEL_6_1;
        case C2Config::LEVEL_AVC_6_2: return V4L2_MPEG_VIDEO_H264_LEVEL_6_2;
        default:                      return V4L2_MPEG_VIDEO_H264_LEVEL_5_1;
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
    switch (level) {
        case C2Config::LEVEL_HEVC_MAIN_1:   lvl = V4L2_MPEG_VIDEO_HEVC_LEVEL_1; break;
        case C2Config::LEVEL_HEVC_MAIN_2:   lvl = V4L2_MPEG_VIDEO_HEVC_LEVEL_2; break;
        case C2Config::LEVEL_HEVC_MAIN_2_1: lvl = V4L2_MPEG_VIDEO_HEVC_LEVEL_2_1; break;
        case C2Config::LEVEL_HEVC_MAIN_3:   lvl = V4L2_MPEG_VIDEO_HEVC_LEVEL_3; break;
        case C2Config::LEVEL_HEVC_MAIN_3_1: lvl = V4L2_MPEG_VIDEO_HEVC_LEVEL_3_1; break;
        case C2Config::LEVEL_HEVC_MAIN_4:   lvl = V4L2_MPEG_VIDEO_HEVC_LEVEL_4; break;
        case C2Config::LEVEL_HEVC_HIGH_4:   lvl = V4L2_MPEG_VIDEO_HEVC_LEVEL_4; tier = V4L2_MPEG_VIDEO_HEVC_TIER_HIGH; break;
        case C2Config::LEVEL_HEVC_MAIN_4_1: lvl = V4L2_MPEG_VIDEO_HEVC_LEVEL_4_1; break;
        case C2Config::LEVEL_HEVC_HIGH_4_1: lvl = V4L2_MPEG_VIDEO_HEVC_LEVEL_4_1; tier = V4L2_MPEG_VIDEO_HEVC_TIER_HIGH; break;
        case C2Config::LEVEL_HEVC_MAIN_5:   lvl = V4L2_MPEG_VIDEO_HEVC_LEVEL_5; break;
        case C2Config::LEVEL_HEVC_HIGH_5:   lvl = V4L2_MPEG_VIDEO_HEVC_LEVEL_5; tier = V4L2_MPEG_VIDEO_HEVC_TIER_HIGH; break;
        case C2Config::LEVEL_HEVC_MAIN_5_1: lvl = V4L2_MPEG_VIDEO_HEVC_LEVEL_5_1; break;
        case C2Config::LEVEL_HEVC_HIGH_5_1: lvl = V4L2_MPEG_VIDEO_HEVC_LEVEL_5_1; tier = V4L2_MPEG_VIDEO_HEVC_TIER_HIGH; break;
        case C2Config::LEVEL_HEVC_MAIN_5_2: lvl = V4L2_MPEG_VIDEO_HEVC_LEVEL_5_2; break;
        case C2Config::LEVEL_HEVC_HIGH_5_2: lvl = V4L2_MPEG_VIDEO_HEVC_LEVEL_5_2; tier = V4L2_MPEG_VIDEO_HEVC_TIER_HIGH; break;
        case C2Config::LEVEL_HEVC_MAIN_6:   lvl = V4L2_MPEG_VIDEO_HEVC_LEVEL_6; break;
        case C2Config::LEVEL_HEVC_HIGH_6:   lvl = V4L2_MPEG_VIDEO_HEVC_LEVEL_6; tier = V4L2_MPEG_VIDEO_HEVC_TIER_HIGH; break;
        case C2Config::LEVEL_HEVC_MAIN_6_1: lvl = V4L2_MPEG_VIDEO_HEVC_LEVEL_6_1; break;
        case C2Config::LEVEL_HEVC_HIGH_6_1: lvl = V4L2_MPEG_VIDEO_HEVC_LEVEL_6_1; tier = V4L2_MPEG_VIDEO_HEVC_TIER_HIGH; break;
        case C2Config::LEVEL_HEVC_MAIN_6_2: lvl = V4L2_MPEG_VIDEO_HEVC_LEVEL_6_2; break;
        case C2Config::LEVEL_HEVC_HIGH_6_2: lvl = V4L2_MPEG_VIDEO_HEVC_LEVEL_6_2; tier = V4L2_MPEG_VIDEO_HEVC_TIER_HIGH; break;
        default: break;
    }
    if (outLevel) *outLevel = lvl;
    if (outTier) *outTier = tier;
}

static int32_t C2Vp8ProfileToV4l2(uint32_t profile) {
    switch (profile) {
        case C2Config::PROFILE_VP8_1: return V4L2_MPEG_VIDC_VIDEO_VP8_VERSION_1;
        case C2Config::PROFILE_VP8_2: return V4L2_MPEG_VIDC_VIDEO_VP8_VERSION_2;
        case C2Config::PROFILE_VP8_3: return V4L2_MPEG_VIDC_VIDEO_VP8_VERSION_3;
        case C2Config::PROFILE_VP8_0:
        default:                      return V4L2_MPEG_VIDC_VIDEO_VP8_VERSION_0;
    }
}

static constexpr int32_t kHalPixFmtRgba8888 = 0x1;

static bool NeedsC2dConversion(const GraphicHandleInfo& ginfo) {
    // Determine whether input color/format conversion via C2D is required:
    // ALWAYS convert HAL_PIXEL_FORMAT_RGBA_8888 (both linear and UBWC) via C2D to NV12/NV12_UBWC
    // before Venus encoding (msm_vidc enumerates RGBA8888_UBWC in ENUM_FMT even when Venus FW
    // cannot encode it natively without SFR/corruption).
    return ginfo.format == kHalPixFmtRgba8888;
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

    mHwError = false;
    mFlushing = false;
    mFlushDoneMask = 0;
    mInputConfigured = false;
    mUsesC2d = false;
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
    ALOGI("[%s] started (secure=%d, %ux%u, br=%u, capBufs=%u, capSize=%u)",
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
    mFlushing = true;
    mFlushDoneMask = 0;
    constexpr uint32_t expected = V4L2_CMD_FLUSH_OUTPUT | V4L2_CMD_FLUSH_CAPTURE;
    if (mV4l2.flush(expected)) {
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
        if (mState == State::RELEASED || mState == State::STOPPED) {
            return C2_BAD_STATE;
        }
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
    ALOGI("[%s] stopped", mDesc.c2Name.c_str());
    return C2_OK;
}

c2_status_t OpenC2Encoder::reset() {
    {
        std::lock_guard<std::mutex> lk(mLock);
        if (mState == State::RELEASED) return C2_BAD_STATE;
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

    mFlushing = true;
    mFlushDoneMask = 0;

    const bool outWasStreaming = mV4l2.isStreaming(V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE);
    const bool capWasStreaming = mV4l2.isStreaming(V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE);

    auto anySlotInDriver = [&]() -> bool {
        for (const auto& s : mOutputSlots) if (s.inUseByDriver) return true;
        for (const auto& s : mCaptureSlots) if (s.inUseByDriver) return true;
        return false;
    };

    if (outWasStreaming && capWasStreaming) {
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
                queueAllNonSecureCaptureSlotsLocked();
                if (!mV4l2.streamOn(V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE)) {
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
    if (!mDesc.isSecure && mCaptureStreamingStarted) {
        queueAllNonSecureCaptureSlotsLocked();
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

        // Release input C2Buffer from in-flight work on OUTPUT DQBUF
        for (auto& w : mInFlightWork) {
            if (w->input.ordinal.frameIndex.peeku() == frameIdx ||
                static_cast<int64_t>(w->input.ordinal.timestamp.peeku()) == tsUs) {
                w->input.buffers.clear();
                break;
            }
        }
        // Wake up workerLoop immediately so it can pump the next pending frame into this free slot
        notifyWorkerLocked();

        // If Venus rejected/dropped the input frame before encoding, complete its work immediately
        // so CCodec never hangs waiting for an output that will never arrive.
        const bool dropped = (ev.flags & (V4L2_BUF_FLAG_ERROR |
                                          V4L2_BUF_FLAG_DATA_CORRUPT |
                                          V4L2_BUF_FLAG_INPUT_UNSUPPORTED)) != 0;
        if (dropped && !mFlushing && !mWorkerStop && mState == State::RUNNING) {
            for (auto it = mInFlightWork.begin(); it != mInFlightWork.end(); ++it) {
                if ((*it)->input.ordinal.frameIndex.peeku() == frameIdx ||
                    static_cast<int64_t>((*it)->input.ordinal.timestamp.peeku()) == tsUs) {
                    auto w = std::move(*it);
                    mInFlightWork.erase(it);
                    if (w->worklets.empty()) w->worklets.emplace_back(new C2Worklet());
                    w->worklets.front()->output.ordinal = w->input.ordinal;
                    w->worklets.front()->output.flags = C2FrameData::FLAG_DROP_FRAME;
                    w->workletsProcessed = 1u;
                    w->result = C2_OK;
                    doneList.push_back(std::move(w));
                    listener = mListener;
                    break;
                }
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

        if (mFlushing || mWorkerStop || mState != State::RUNNING) {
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
                worklet->output.flags = C2FrameData::FLAG_CODEC_CONFIG;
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
                    bool lastOrphan = mInFlightWork.empty() && doneList.empty();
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
                    mV4l2.sendStartCmd();
                }
            }
            notifyWorkerLocked();
        } else {
            // Non-secure encoder path: invalidate cached bitstream before CPU read
            if (payloadLen > 0) {
                slot.bitstream.syncStart(/*forWrite=*/false);
            }
            const uint8_t* srcPtr =
                (slot.bitstream.vaddr && dataOffset + payloadLen <= slot.bitstream.size)
                    ? (static_cast<const uint8_t*>(slot.bitstream.vaddr) + dataOffset)
                    : nullptr;

            if (isCsd && payloadLen > 0 && srcPtr) {
                mPendingCsd.insert(mPendingCsd.end(), srcPtr, srcPtr + payloadLen);
                slot.bitstream.syncEnd(/*forWrite=*/false);
                ALOGD("[%s] Stashed %u bytes of encoder CSD (total %zu)",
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
                    if (work->worklets.empty()) work->worklets.emplace_back(new C2Worklet());
                    auto& worklet = work->worklets.front();
                    worklet->output.ordinal = work->input.ordinal;
                    uint32_t outFlags = heicIntermediateTile ? C2FrameData::FLAG_INCOMPLETE : 0u;
                    if (isEos && !mDrainNoEosActive && mInFlightWork.empty()) {
                        outFlags |= C2FrameData::FLAG_END_OF_STREAM;
                    }
                    worklet->output.flags = static_cast<C2FrameData::flags_t>(outFlags);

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

                    // Guard memcpy with payloadLen > 0 and valid pointers.
                    // Fetch linear block unlocked so mLock is never held across allocator calls.
                    c2_status_t outResult = C2_OK;
                    if (payloadLen > 0 && srcPtr && ensureBlockPoolLocked()) {
                        auto pool = mBlockPool;
                        std::shared_ptr<C2LinearBlock> outBlock;
                        C2MemoryUsage usage(C2MemoryUsage::CPU_READ | C2MemoryUsage::CPU_WRITE);
                        // Bucket linear block size to 64 KB so BufferPool recycles blocks and
                        // C2AllocatorIon::mapUsage hits its LRU cache instead of churning per frame.
                        const uint32_t allocSize = (payloadLen + 65535u) & ~65535u;
                        lk.unlock();
                        c2_status_t st = C2_OK;
                        for (int attempt = 0; attempt < 3; ++attempt) {
                            st = pool->fetchLinearBlock(allocSize, usage, &outBlock);
                            if (st == C2_OK && outBlock) break;
                            if (st != C2_BLOCKING && st != C2_TIMED_OUT) break;
                            ::usleep(5000);
                        }
                        lk.lock();
                        if (!mFlushing && !mWorkerStop && st == C2_OK && outBlock &&
                            ev.index < mCaptureSlots.size()) {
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
                        } else if (!mFlushing && !mWorkerStop) {
                            ALOGW("[%s] Encoder linear output block alloc failed (st=%d len=%u)",
                                  mDesc.c2Name.c_str(), st, payloadLen);
                            outResult = (st != C2_OK) ? st : C2_NO_MEMORY;
                        }
                    } else if (payloadLen > 0) {
                        outResult = C2_NO_MEMORY;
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
                    while (!mInFlightWork.empty()) {
                        auto orphan = std::move(mInFlightWork.front());
                        mInFlightWork.pop_front();
                        bool isFinal = mInFlightWork.empty();
                        if (orphan->worklets.empty()) orphan->worklets.emplace_back(new C2Worklet());
                        orphan->worklets.front()->output.ordinal = orphan->input.ordinal;
                        orphan->worklets.front()->output.flags =
                            (isFinal && !wasNoEosDrain)
                                ? C2FrameData::FLAG_END_OF_STREAM
                                : C2FrameData::FLAG_DROP_FRAME;
                        orphan->workletsProcessed = 1u;
                        orphan->result = C2_OK;
                        doneList.push_back(std::move(orphan));
                        listener = mListener;
                    }
                    if (wasNoEosDrain) {
                        mV4l2.sendStartCmd();
                        if (mV4l2.isOpen() && !mFlushing && !mWorkerStop && slot.bitstream.valid()) {
                            if (mV4l2.qBufCapture(ev.index, slot.bitstream.dmabufFd,
                                                  static_cast<uint32_t>(slot.bitstream.size))) {
                                slot.inUseByDriver = true;
                            }
                        }
                    }
                }
            }

            // Re-queue capture buffer immediately (skip after real EOS to avoid post-stop -EINVAL)
            if (!isEos && mV4l2.isOpen() && !mFlushing && !mWorkerStop && slot.bitstream.valid()) {
                if (mV4l2.qBufCapture(ev.index, slot.bitstream.dmabufFd,
                                      static_cast<uint32_t>(slot.bitstream.size))) {
                    slot.inUseByDriver = true;
                }
            }
        }
    }

    if (!doneList.empty() && listener) {
        listener->onWorkDone_nb(shared_from_this(), std::move(doneList));
    }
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
        ALOGE("[%s] Fatal V4L2 encoder error event=0x%x", mDesc.c2Name.c_str(), eventType);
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
}

bool OpenC2Encoder::initV4l2Locked() {
    if (!mV4l2.open(/*isDecoder=*/false)) {
        return false;
    }

    if (mDesc.isSecure) {
        if (!mV4l2.setCtrl(V4L2_CID_MPEG_VIDC_VIDEO_SECURE, 1)) {
            ALOGE("[%s] Failed to enable V4L2_CID_MPEG_VIDC_VIDEO_SECURE", mDesc.c2Name.c_str());
            return false;
        }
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
    if (mDesc.codecType == CodecType::HEIC) {
        if (!mV4l2.setCtrl(V4L2_CID_MPEG_VIDC_IMG_GRID_SIZE, 1)) {
            ALOGE("[%s] Failed to enable HEIC grid mode", mDesc.c2Name.c_str());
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

    // 1. Configure compressed CAPTURE_MPLANE (bitstream output)
    struct v4l2_format capFmt {};
    if (!mV4l2.setFmt(V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, capWidth, capHeight, codecFourcc, &capFmt)) {
        return false;
    }
    mV4l2.getFmt(V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, &capFmt);
    mCaptureBufSize = std::max<uint32_t>(256u * 1024u, capFmt.fmt.pix_mp.plane_fmt[0].sizeimage);

    // 2. Rate control, QP bounds, priority, operating rate
    // Venus requires V4L2_CID_MPEG_VIDEO_FRAME_RC_ENABLE = 1
    // for CQ mode as well as CBR/VBR.
    const HardwareCaps hwCaps = ProbeHardwareCaps(/*isDecoder=*/false, mDesc.codecType, mDesc.isSecure);
    const bool codecSupportsCq =
        (mDesc.codecType == CodecType::HEVC || mDesc.codecType == CodecType::HEIC);
    mUsesConstantQuality = mDesc.isCqMode ||
                      (codecSupportsCq && bitrateMode == C2Config::BITRATE_IGNORE);
    mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_FRAME_RC_ENABLE, 1);
    mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_BITRATE_MODE,
                  C2BitrateModeToV4l2(bitrateMode, mUsesConstantQuality));
    if (mUsesConstantQuality) {
        mV4l2.setCtrl(V4L2_CID_MPEG_VIDC_COMPRESSION_QUALITY,
                      static_cast<int32_t>(mIntfHelper->getQuality()));
    } else {
        mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_BITRATE, static_cast<int32_t>(bitrate));
    }

    int32_t minI = 0, maxI = 0, minP = 0, maxP = 0, minB = 0, maxB = 0;
    if (mIntfHelper->getQpBounds(&minI, &maxI, &minP, &maxP, &minB, &maxB)) {
        // Pack per-frame-type QP bounds as I | (P << 8) | (B << 16)
        // in V4L2_CID_MPEG_VIDEO_HEVC_MIN_QP / MAX_QP uniformly across codecs.
        const int32_t loI = std::clamp(minI, 1, 51);
        const int32_t hiI = std::clamp(maxI, loI, 51);
        const int32_t loP = std::clamp(minP, 1, 51);
        const int32_t hiP = std::clamp(maxP, loP, 51);
        const int32_t loB = std::clamp(minB, 1, 51);
        const int32_t hiB = std::clamp(maxB, loB, 51);
        const int32_t minPacked = loI | (loP << 8) | (loB << 16);
        const int32_t maxPacked = hiI | (hiP << 8) | (hiB << 16);
        mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_HEVC_MIN_QP, minPacked);
        mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_HEVC_MAX_QP, maxPacked);
    }

    // Codec2 real-time priority: < 0 is realtime (V4L2 0), >= 0 is non-realtime (V4L2 1).
    mV4l2.setCtrl(V4L2_CID_MPEG_VIDC_VIDEO_PRIORITY, mIntfHelper->getPriority() < 0 ? 0 : 1);
    if (mIntfHelper->getLowLatency()) {
        // Configure encoder low-latency mode
        mV4l2.setCtrl(V4L2_CID_MPEG_VIDC_VIDEO_LOWLATENCY_MODE, V4L2_MPEG_MSM_VIDC_ENABLE);
    }
    if (hwCaps.hasOperatingRate) {
        mV4l2.setOperatingRate(mIntfHelper->getOperatingRate());
    }
    mLastComplexity = -1;
    mV4l2.getCtrl(V4L2_CID_MPEG_VIDC_VENC_COMPLEXITY, &mLastComplexity);
    const int32_t complexity = static_cast<int32_t>(mIntfHelper->getComplexity());
    if (mLastComplexity >= 0 && complexity != mLastComplexity &&
        mV4l2.setCtrl(V4L2_CID_MPEG_VIDC_VENC_COMPLEXITY, complexity)) {
        mLastComplexity = complexity;
    }
    mLastBitrate = bitrate;

    // 3. GOP / P-frames, B-frames, temporal layering, headers
    uint32_t pFrames = 29u;
    if (iPeriod == UINT32_MAX) {
        pFrames = static_cast<uint32_t>(std::numeric_limits<int32_t>::max());
    } else if (iPeriod > 0) {
        pFrames = iPeriod - 1u;
    }
    uint32_t bFrames = mIntfHelper->getLowLatency() ? 0u : mIntfHelper->getBFrames();
    if (mDesc.codecType == CodecType::VP8 || mDesc.codecType == CodecType::HEIC) {
        bFrames = 0;
    } else if (mDesc.codecType == CodecType::AVC) {
        const int32_t avcProf = C2AvcProfileToV4l2(mIntfHelper->getProfile());
        if (avcProf == V4L2_MPEG_VIDEO_H264_PROFILE_BASELINE ||
            avcProf == V4L2_MPEG_VIDEO_H264_PROFILE_CONSTRAINED_BASELINE) {
            bFrames = 0;
        }
    }
    mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_GOP_SIZE, static_cast<int32_t>(pFrames));
    mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_B_FRAMES, static_cast<int32_t>(bFrames));
    if (mDesc.codecType == CodecType::AVC || mDesc.codecType == CodecType::HEVC ||
        mDesc.codecType == CodecType::HEIC) {
        const uint32_t prependMode = mIntfHelper->getPrependHeaderMode();
        mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_PREPEND_SPSPPS_TO_IDR,
                      (prependMode == C2Config::PREPEND_HEADER_TO_NONE) ? 0 : 1);
    }

    // 4. Codec-specific profile / level / tier / entropy / loop filter / Hier-P/B / SAR / slice / LTR
    auto configureHierLayers = [&](uint32_t layers, uint32_t bLayers) {
        if (layers <= 1) return;
        const bool isHierB = (bLayers > 0 && bLayers < layers);
        if (isHierB) {
            mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_HEVC_HIER_CODING_TYPE,
                          V4L2_MPEG_VIDEO_HEVC_HIERARCHICAL_CODING_B);
            mV4l2.setCtrl(V4L2_CID_MPEG_VIDC_VIDEO_HEVC_MAX_HIER_CODING_LAYER,
                          static_cast<int32_t>(bLayers));
            mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_HEVC_HIER_CODING_LAYER,
                          static_cast<int32_t>(layers - bLayers));
        } else {
            mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_HEVC_HIER_CODING_TYPE,
                          V4L2_MPEG_VIDEO_HEVC_HIERARCHICAL_CODING_P);
            mV4l2.setCtrl(V4L2_CID_MPEG_VIDC_VIDEO_HEVC_MAX_HIER_CODING_LAYER,
                          static_cast<int32_t>(layers));
            mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_HEVC_HIER_CODING_LAYER,
                          static_cast<int32_t>(layers));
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
    };

    const uint32_t hierLayers = mIntfHelper->getTemporalLayerCount();
    const uint32_t hierBLayers = mIntfHelper->getTemporalBLayerCount();
    if (mDesc.codecType == CodecType::AVC) {
        uint32_t c2Prof = mIntfHelper->getProfile();
        int32_t v4l2Prof = C2AvcProfileToV4l2(c2Prof);
        mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_H264_PROFILE, v4l2Prof);
        mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_H264_LEVEL, C2AvcLevelToV4l2(mIntfHelper->getLevel()));
        bool isBaseline = (v4l2Prof == V4L2_MPEG_VIDEO_H264_PROFILE_BASELINE ||
                           v4l2Prof == V4L2_MPEG_VIDEO_H264_PROFILE_CONSTRAINED_BASELINE);
        const int32_t reqEntropy = mIntfHelper->getEncEntropyMode();
        const int32_t entropyMode = (reqEntropy == 0 || reqEntropy == 1)
                                        ? reqEntropy
                                        : (isBaseline ? V4L2_MPEG_VIDEO_H264_ENTROPY_MODE_CAVLC
                                                      : V4L2_MPEG_VIDEO_H264_ENTROPY_MODE_CABAC);
        mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_H264_ENTROPY_MODE, entropyMode);
        if (v4l2Prof == V4L2_MPEG_VIDEO_H264_PROFILE_HIGH ||
            v4l2Prof == V4L2_MPEG_VIDEO_H264_PROFILE_CONSTRAINED_HIGH) {
            mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_H264_8X8_TRANSFORM, 1);
        }
        mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_H264_LOOP_FILTER_MODE,
                      V4L2_MPEG_VIDEO_H264_LOOP_FILTER_MODE_ENABLED);
        mV4l2.setCtrl(V4L2_CID_MPEG_VIDC_VIDEO_VUI_TIMING_INFO, V4L2_MPEG_MSM_VIDC_ENABLE);
        configureHierLayers(hierLayers, hierBLayers);
    } else if (mDesc.codecType == CodecType::HEVC || mDesc.codecType == CodecType::HEIC) {
        const uint32_t c2HevcProf = mIntfHelper->getProfile();
        if (c2HevcProf == C2Config::PROFILE_HEVC_MAIN_10 &&
            OpenC2PlatformConfig::Get().encDisable10BitHevc()) {
            ALOGE("[%s] 10-bit HEVC profile (MAIN_10) disabled by vidc_enc_disable_10bit_hevc",
                  mDesc.c2Name.c_str());
            return false;
        }
        const int32_t v4l2HevcProf = C2HevcProfileToV4l2(c2HevcProf);
        if (!mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_HEVC_PROFILE, v4l2HevcProf) &&
            c2HevcProf == C2Config::PROFILE_HEVC_MAIN_10) {
            ALOGE("[%s] 10-bit HEVC profile (MAIN_10) not supported by VIDC hardware",
                  mDesc.c2Name.c_str());
            return false;
        }
        int32_t hevcLvl = V4L2_MPEG_VIDEO_HEVC_LEVEL_5_1;
        int32_t hevcTier = V4L2_MPEG_VIDEO_HEVC_TIER_MAIN;
        C2HevcLevelToV4l2(mIntfHelper->getLevel(), &hevcLvl, &hevcTier);
        mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_HEVC_LEVEL, hevcLvl);
        mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_HEVC_TIER, hevcTier);
        if (mDesc.codecType != CodecType::HEIC) {
            configureHierLayers(hierLayers, hierBLayers);
        }
    } else if (mDesc.codecType == CodecType::VP8) {
        mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_VP8_PROFILE, V4L2_MPEG_VIDEO_VP8_PROFILE_0);
        mV4l2.setCtrl(V4L2_CID_MPEG_VIDC_VIDEO_VP8_PROFILE_LEVEL,
                      C2Vp8ProfileToV4l2(mIntfHelper->getProfile()));
        configureHierLayers(hierLayers, hierBLayers);
    }

    // Optional initial QP per frame type (qti-ext-enc-initial-qp).
    // msm_venc uses V4L2_CID_MPEG_VIDEO_HEVC_I/P/B_FRAME_QP uniformly across codecs.
    int32_t initQpI = 0, initQpP = 0, initQpB = 0;
    bool enQpI = false, enQpP = false, enQpB = false;
    if (mIntfHelper->getEncInitQp(&initQpI, &initQpP, &initQpB, &enQpI, &enQpP, &enQpB)) {
        if (enQpI) mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_HEVC_I_FRAME_QP, initQpI);
        if (enQpP) mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_HEVC_P_FRAME_QP, initQpP);
        if (enQpB) mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_HEVC_B_FRAME_QP, initQpB);
    }

    // Optional multi-slice configuration (only when explicitly requested, matching venc_set_multislice_cfg)
    if (mDesc.codecType == CodecType::AVC || mDesc.codecType == CodecType::HEVC) {
        const uint32_t sliceBytes = mIntfHelper->getSliceSpacingBytes();
        const uint32_t sliceMb = mIntfHelper->getSliceSpacingMb();
        if (sliceBytes > 0) {
            if (mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_MULTI_SLICE_MODE,
                              V4L2_MPEG_VIDEO_MULTI_SLICE_MODE_MAX_BYTES)) {
                mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_MULTI_SLICE_MAX_BYTES,
                              static_cast<int32_t>(sliceBytes));
            }
        } else if (sliceMb > 0) {
            if (mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_MULTI_SLICE_MODE,
                              V4L2_MPEG_VIDEO_MULTI_SLICE_MODE_MAX_MB)) {
                mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_MULTI_SLICE_MAX_MB,
                              static_cast<int32_t>(sliceMb));
            }
        }

        // Optional Long-Term Reference (LTR) frame count (matching venc_set_ltrcount)
        const uint32_t ltrCount = mIntfHelper->getLtrCount();
        if (ltrCount > 0) {
            mV4l2.setCtrl(V4L2_CID_MPEG_VIDC_VIDEO_LTRCOUNT, static_cast<int32_t>(ltrCount));
        }

        // Optional VUI Sample Aspect Ratio (matching venc_set_aspectratio)
        uint32_t sarW = 0, sarH = 0;
        if (mIntfHelper->getPixelAspectRatio(&sarW, &sarH)) {
            mV4l2.setEncSarInfo(sarW, sarH);
        }
    }

    mLastHFlip = mLastVFlip = -1;
    mV4l2.getCtrl(V4L2_CID_HFLIP, &mLastHFlip);
    mV4l2.getCtrl(V4L2_CID_VFLIP, &mLastVFlip);
    applyMirrorLocked();

    const auto setOptionalControl = [this](uint32_t id, int32_t value) {
        struct v4l2_queryctrl info {};
        return mV4l2.queryCtrl(id, &info) && !(info.flags & V4L2_CTRL_FLAG_DISABLED) &&
               value >= info.minimum && value <= info.maximum && mV4l2.setCtrl(id, value);
    };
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
    mLastExternalBlur = -1;
    if (blur != 0 && IsValidBlur(blur, width, height) &&
        setOptionalControl(V4L2_CID_MPEG_VIDC_VIDEO_BLUR_DIMENSIONS, blur) && blur != 2) {
        mLastExternalBlur = blur;
    }

    // Superframe batching (qti-ext-enc-super-frame)
    const int32_t superFrame = mIntfHelper->getEncSuperFrame();
    if (superFrame > 0) {
        setOptionalControl(V4L2_CID_MPEG_VIDC_SUPERFRAME, superFrame);
    }

    // External CVP metadata & skip ratio (qti-ext-enc-cvp-metadata, qti-ext-enc-cvp-skip-ratio)
    mEncCvpEnabled = false;
    mLastCvpSkipRatio = -1;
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
    mEncRoiEnabled = false;
    const int32_t roiInfo = mIntfHelper->getEncRoiInfo();
    if (roiInfo != 0 && (mDesc.codecType == CodecType::AVC || mDesc.codecType == CodecType::HEVC)) {
        const int32_t roiType = (roiInfo == 2) ? V4L2_CID_MPEG_VIDC_VIDEO_ROI_TYPE_2BYTE
                                               : V4L2_CID_MPEG_VIDC_VIDEO_ROI_TYPE_2BIT;
        if (setOptionalControl(V4L2_CID_MPEG_VIDC_VIDEO_ROI_TYPE, roiType) &&
            setOptionalControl(V4L2_CID_MPEG_VIDC_VIDEO_EXTRADATA, EXTRADATA_ENC_INPUT_ROI)) {
            mEncRoiEnabled = true;
        }
    }

    // 5. Rotation & input crop
    int32_t rot = mIntfHelper->getRotation();
    if (rot == 90 || rot == 180 || rot == 270) {
        mV4l2.setCtrl(V4L2_CID_ROTATE, rot);
    }
    uint32_t cl = 0, ct = 0, cw = 0, ch = 0;
    if (mIntfHelper->getInputCrop(&cl, &ct, &cw, &ch) &&
        (cl > 0 || ct > 0 || cw < width || ch < height)) {
        mV4l2.setCrop(V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, cl, ct, cw, ch);
    }

    // 6. Honor requested intra-refresh mode instead of hardcoding cyclic.
    uint32_t irMode = mIntfHelper->getIntraRefreshMode();
    float irPeriod = mIntfHelper->getIntraRefreshPeriod();
    if (irMode != C2Config::INTRA_REFRESH_DISABLED && irPeriod > 0.0f) {
        int32_t mbs = std::max<int32_t>(1, static_cast<int32_t>(irPeriod));
        if (irMode == C2Config::INTRA_REFRESH_ARBITRARY) {
            mV4l2.setCtrl(V4L2_CID_MPEG_VIDC_VIDEO_INTRA_REFRESH_RANDOM, mbs);
        } else {
            mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_CYCLIC_INTRA_REFRESH_MB, mbs);
        }
    }

    // 7. Platform tunables from system_properties.xml (gated by driver-probed control support)
    const auto& cfg = OpenC2PlatformConfig::Get();
    if (cfg.encBitrateSavings() > 0 && hwCaps.hasBitrateSavings) {
        mV4l2.setCtrl(V4L2_CID_MPEG_VIDC_VENC_BITRATE_SAVINGS, cfg.encBitrateSavings());
    }
    if (cfg.encCscCustomMatrix() && hwCaps.hasVpeCscCustomMatrix) {
        mV4l2.setCtrl(V4L2_CID_MPEG_VIDC_VIDEO_VPE_CSC_CUSTOM_MATRIX, 1);
    }

    // 8. Color aspects & HDR10 static metadata
    mEffectiveColorAspects = mIntfHelper->getColorAspects();
    applyColorAspectsLocked(mEffectiveColorAspects);
    C2HdrStaticMetadataStruct hdrIn {};
    if (mIntfHelper->getHdrStaticInput(&hdrIn)) {
        mV4l2.setEncHdrStaticInfo(hdrIn);
    }

    mLastFrameRate = mV4l2.setFrameRate(fps) ? fps : 0.0f;

    // 9. Request CAPTURE_MPLANE bitstream slots
    int32_t minCap = static_cast<int32_t>(kDefaultEncOutSlots);
    mV4l2.getCtrl(V4L2_CID_MIN_BUFFERS_FOR_CAPTURE, &minCap);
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
                ALOGE("[%s] Failed to allocate encoder output buffer %u", mDesc.c2Name.c_str(), i);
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

bool OpenC2Encoder::ensureInputPortConfiguredLocked(const GraphicHandleInfo& ginfo) {
    const uint32_t width = mIntfHelper->getWidth();
    const uint32_t height = mIntfHelper->getHeight();

    if (mInputConfigured) {
        // Reconfigure C2D surface parameters if UBWC flag or stride changes mid-stream
        if (mUsesC2d && mC2d.needsReconfig(width, height, ginfo.width, ginfo.flags)) {
            const auto outMode =
                (mLastV4l2InFmt == V4L2_PIX_FMT_NV12_512)
                    ? OpenC2C2d::OutputMode::NV12_512
                    : (mLastV4l2InFmt == V4L2_PIX_FMT_NV12
                           ? OpenC2C2d::OutputMode::NV12_128M
                           : OpenC2C2d::OutputMode::NV12_UBWC);
            const bool fullRange = (mEffectiveColorAspects.range == C2Color::RANGE_FULL);
            mC2d.configureRgbaToYuv(width, height, ginfo.width, ginfo.flags, outMode, fullRange);
        }
        return true;
    }

    uint32_t v4l2InFmt = V4l2Device::HalPixFmtToV4l2PixFmt(ginfo.format, ginfo.isUbwc);
    mUsesC2d = false;

    // Route all HAL_PIXEL_FORMAT_RGBA_8888 inputs (linear & UBWC) through C2D.
    if (NeedsC2dConversion(ginfo)) {
        if (mDesc.isSecure) {
            ALOGE("[%s] Cannot run C2D RGBA conversion on secure session", mDesc.c2Name.c_str());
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
        const bool use8BitLinear = (OpenC2PlatformConfig::Get().encLinearColorFormat() & 0x1) != 0;
        const auto prefMode = (mDesc.codecType == CodecType::HEIC)
                                  ? OpenC2C2d::OutputMode::NV12_512
                                  : (use8BitLinear ? OpenC2C2d::OutputMode::NV12_128M
                                                   : OpenC2C2d::OutputMode::NV12_UBWC);
        if (!mC2d.configureRgbaToYuv(width, height, ginfo.width, ginfo.flags, prefMode, fullRange)) {
            ALOGE("[%s] C2D configuration failed for RGBA_8888 (ubwc=%d %ux%u stride=%u)",
                  mDesc.c2Name.c_str(), ginfo.isUbwc ? 1 : 0, width, height, ginfo.width);
            return false;
        }
        mUsesC2d = true;
        v4l2InFmt = mC2d.v4l2OutputPixFmt();
        mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_B_FRAMES, 0);
    }

    if (!mV4l2.setFmt(V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, width, height, v4l2InFmt)) {
        if (v4l2InFmt != V4L2_PIX_FMT_NV12) {
            ALOGW("[%s] S_FMT(%s) failed; falling back to NV12",
                  mDesc.c2Name.c_str(), V4l2Device::V4l2PixFmtName(v4l2InFmt));
            v4l2InFmt = V4L2_PIX_FMT_NV12;
            if (mUsesC2d) {
                if (!mC2d.configureRgbaToYuv(width, height, ginfo.width, ginfo.flags,
                                             OpenC2C2d::OutputMode::NV12_128M,
                                             mEffectiveColorAspects.range == C2Color::RANGE_FULL)) {
                    return false;
                }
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

    if (mUsesC2d) {
        const uint32_t yuvSize = std::max<uint32_t>(
            mC2d.outputBufSize(), outFmt.fmt.pix_mp.plane_fmt[0].sizeimage);
        const bool cached = !mC2d.isUsingGpuC2d();
        for (uint32_t i = 0; i < mOutputBufCount; ++i) {
            if (!mOutputSlots[i].c2dYuv.alloc(yuvSize, cached, /*mapCpu=*/true)) {
                ALOGE("[%s] Failed to allocate C2D YUV buffer %u (size=%u)",
                      mDesc.c2Name.c_str(), i, yuvSize);
                return false;
            }
        }
    }

    if (outFmt.fmt.pix_mp.num_planes == 2) {
        const uint32_t extraSize = outFmt.fmt.pix_mp.plane_fmt[1].sizeimage;
        if (extraSize < sizeof(struct msm_vidc_extradata_header)) return false;
        for (auto& slot : mOutputSlots) {
            if (!slot.inputExtradata.alloc(extraSize)) {
                ALOGE("[%s] Failed to allocate %u bytes for input extradata",
                      mDesc.c2Name.c_str(), extraSize);
                return false;
            }
        }
    }

    if (!mDesc.isSecure && !mCaptureStreamingStarted) {
        if (!queueAllNonSecureCaptureSlotsLocked() ||
            !mV4l2.streamOn(V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE)) {
            ALOGE("[%s] Failed to start encoder CAPTURE stream", mDesc.c2Name.c_str());
            return false;
        }
        mCaptureStreamingStarted = true;
    }

    mLastV4l2InFmt = v4l2InFmt;
    mInputConfigured = true;
    const uint64_t inUsage = (mIntf && mIntf->helper()) ? mIntf->helper()->getInputUsage() : 0u;
    const bool v4l2Ubwc = (v4l2InFmt == V4L2_PIX_FMT_NV12_UBWC ||
                           v4l2InFmt == V4L2_PIX_FMT_NV12_TP10_UBWC ||
                           v4l2InFmt == V4L2_PIX_FMT_NV12_P010_UBWC ||
                           v4l2InFmt == V4L2_PIX_FMT_RGBA8888_UBWC);
    ALOGI("[%s] Configured encoder input port: %ux%u halFmt=%s(0x%x) srcUbwc=%d inUsage=0x%llx c2d=%d(gpu=%d) -> v4l2Fmt=%s(0x%x) ubwc=%d slots=%u",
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

        lk.unlock();
        std::shared_ptr<C2LinearBlock> blk;
        C2Fence fetchFence;
        c2_status_t st = pool->fetchLinearBlock(allocLen, usage, &blk, &fetchFence);
        if (st == C2_OK && blk && !fetchFence.ready()) {
            constexpr c2_nsecs_t kFenceWaitNs = 50000000LL;  // 50ms defensive wait
            st = fetchFence.wait(kFenceWaitNs);
        }
        lk.lock();

        if (mFlushing || mWorkerStop || mHwError || i >= mCaptureSlots.size()) return C2_OK;
        if (st != C2_OK || !blk) {
            return (st == C2_BLOCKING || st == C2_TIMED_OUT) ? C2_BLOCKING : C2_NO_MEMORY;
        }

        const C2Handle* h = blk->handle();
        int fd = (h && h->numFds > 0) ? h->data[0] : -1;
        if (fd < 0) {
            ALOGE("[%s] Secure encoder linear block has invalid dmabuf fd", mDesc.c2Name.c_str());
            return C2_CORRUPTED;
        }

        auto& slot = mCaptureSlots[i];
        slot.secureBlock = std::move(blk);
        slot.dmabufFd = fd;
        slot.allocSize = std::max<uint32_t>(allocLen, slot.secureBlock->capacity());

        if (mV4l2.qBufCapture(i, slot.dmabufFd, slot.allocSize)) {
            slot.inUseByDriver = true;
            if (!mCaptureStreamingStarted) {
                if (mV4l2.streamOn(V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE)) {
                    mCaptureStreamingStarted = true;
                }
            }
        } else {
            slot.secureBlock.reset();
            slot.dmabufFd = -1;
            slot.allocSize = 0;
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
}

void OpenC2Encoder::applyDynamicConfigsLocked() {
    if (!mV4l2.isOpen()) return;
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
    uint32_t br = mIntfHelper->getBitrate();
    if (!mUsesConstantQuality && br != mLastBitrate && br > 0) {
        if (mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_BITRATE, static_cast<int32_t>(br))) {
            mLastBitrate = br;
        }
    }
    const float dynamicFps = mIntfHelper->getEncDynamicFrameRate();
    const float fps = dynamicFps > 0.0f ? dynamicFps : mIntfHelper->getFrameRate();
    const int32_t complexity = static_cast<int32_t>(mIntfHelper->getComplexity());
    if (mLastComplexity >= 0 && complexity != mLastComplexity &&
        mV4l2.setCtrl(V4L2_CID_MPEG_VIDC_VENC_COMPLEXITY, complexity)) {
        mLastComplexity = complexity;
    }
    if (fps > 0.0f && std::fabs(fps - mLastFrameRate) > 0.05f) {
        if (mV4l2.setFrameRate(fps)) {
            mLastFrameRate = fps;
        }
    }
    if (mIntfHelper->getSyncFrameRequestAndClear()) {
        mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_FORCE_KEY_FRAME, 1);
    }
    int32_t ltrIdx = -1;
    if (mIntfHelper->getLtrMarkFrameAndClear(&ltrIdx)) {
        mV4l2.setCtrl(V4L2_CID_MPEG_VIDC_VIDEO_MARKLTRFRAME, ltrIdx);
    }
    if (mIntfHelper->getLtrUseFrameAndClear(&ltrIdx)) {
        mV4l2.setCtrl(V4L2_CID_MPEG_VIDC_VIDEO_USELTRFRAME, ltrIdx);
    }
}

void OpenC2Encoder::teardownV4l2Locked(std::unique_lock<std::mutex>&) {
    // Closing also releases kernel queue references when STREAMOFF fails.
    mV4l2.close();

    for (auto& s : mOutputSlots) {
        if (s.importedHandle) {
            OpenC2Gralloc::Get().freeImportedBuffer(s.importedHandle);
            s.importedHandle = nullptr;
        }
        s.heldC2Buf.reset();
        s.c2dYuv.reset();
        s.inputExtradata.reset();
        s.inUseByDriver = false;
    }
    mOutputSlots.clear();
    mC2d.reset();
    mUsesC2d = false;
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
    mUsesC2d = false;
    mC2d.reset();
    mCaptureStreamingStarted = false;
    mDrainNoEosPending = false;
    mDrainNoEosActive = false;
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
                ALOGW("[%s] Failed to switch encoder C2BlockPool (prev=%llu req=%llu st=%d); clearing stale pool",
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
    std::unique_lock<std::mutex> lk(mLock);
    while (!mWorkerStop && !mHwError) {
        const uint64_t epochBefore = mWake.snapshotLocked();
        c2_status_t secCapSt = C2_OK;
        if (!mFlushing) {
            if (mDesc.isSecure && mInputConfigured) {
                secCapSt = pumpSecureCaptureSlotsLocked(lk);
            }
            pumpOutputLocked(lk);
        }
        const int retryMs = ComputeOutputAllocRetryDelayMs(secCapSt, 0.0f, 0u, 0u);
        mWake.waitLocked(lk, epochBefore, retryMs, [&]() {
            return mWorkerStop || mHwError;
        });
    }
}

void OpenC2Encoder::pumpOutputLocked(std::unique_lock<std::mutex>& lk) {
    while (!mPendingWork.empty() && !mFlushing && !mWorkerStop) {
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
                if (canStopHw && mV4l2.sendStopCmd()) {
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
            ALOGE("[%s] Failed to import encoder input graphic block", mDesc.c2Name.c_str());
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
        if (!mUsesC2d && ginfo.fd >= 0) {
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

        if (mUsesC2d) {
            if (!slot.c2dYuv.valid()) {
                ALOGE("[%s] C2D YUV buffer missing for slot %u", mDesc.c2Name.c_str(), freeIdx);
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
            // Reserve slot & run synchronous C2D conversion unlocked so queue_nb / flush_sm /
            // poll-thread callbacks are never stalled while GPU renders.
            slot.inUseByDriver = true;
            const int dstFd = slot.c2dYuv.dmabufFd;
            void* const dstVaddr = slot.c2dYuv.vaddr;
            const uint32_t dstSz = static_cast<uint32_t>(slot.c2dYuv.size);
            const bool needCpuSync = slot.c2dYuv.isCached;
            lk.unlock();
            if (needCpuSync) mOutputSlots[freeIdx].c2dYuv.syncStart(/*forWrite=*/true);
            const bool c2dOk = mC2d.convert(ginfo.fd, ginfo.size, dstFd, dstVaddr, dstSz);
            if (needCpuSync) mOutputSlots[freeIdx].c2dYuv.syncEnd(/*forWrite=*/true);
            lk.lock();

            // Source RGBA gralloc buffer is no longer needed once C2D finishes
            OpenC2Gralloc::Get().freeImportedBuffer(imported);
            imported = nullptr;
            c2Buf.reset();

            if (mFlushing || mWorkerStop || mHwError || freeIdx >= mOutputSlots.size()) {
                if (freeIdx < mOutputSlots.size()) mOutputSlots[freeIdx].inUseByDriver = false;
                if (work) mPendingWork.push_front(std::move(work));
                return;
            }
            if (!c2dOk) {
                ALOGE("[%s] C2D RGBA->YUV conversion failed for slot %u", mDesc.c2Name.c_str(), freeIdx);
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
            qFd = dstFd;
            qLen = dstSz;
        }

        auto& finalSlot = mOutputSlots[freeIdx];
        finalSlot.importedHandle = imported;
        finalSlot.heldC2Buf = std::move(c2Buf);
        finalSlot.frameIndex = work->input.ordinal.frameIndex.peeku();
        finalSlot.timestampUs = tsUs;
        finalSlot.inUseByDriver = true;

        uint32_t v4l2Flags = isEos ? V4L2_BUF_FLAG_EOS : 0u;
        if (mDesc.codecType == CodecType::HEIC) {
            v4l2Flags |= V4L2_BUF_FLAG_PERF_MODE;
        }
        if (mEncCvpEnabled && mIntfHelper->getEncCvpMetadata() == 0) {
            v4l2Flags |= V4L2_BUF_FLAG_CVPMETADATA_SKIP;
        }
        int extraFd = -1;
        uint32_t extraPayloadLen = 0;
        uint32_t extraAllocLen = 0;
        if (finalSlot.inputExtradata.valid()) {
            finalSlot.inputExtradata.syncStart(/*forWrite=*/true);
            uint8_t* dst = static_cast<uint8_t*>(finalSlot.inputExtradata.vaddr);
            size_t off = 0;
            const int32_t roiInfo = mIntfHelper->getEncRoiInfo();
            if (mEncRoiEnabled && roiInfo != 0 &&
                finalSlot.inputExtradata.size >=
                    sizeof(struct msm_vidc_extradata_header) * 2 + sizeof(struct msm_vidc_roi_qp_payload)) {
                auto* hdr = reinterpret_cast<struct msm_vidc_extradata_header*>(dst + off);
                std::memset(hdr, 0, sizeof(*hdr) + sizeof(struct msm_vidc_roi_qp_payload));
                hdr->size = static_cast<uint32_t>(
                    offsetof(struct msm_vidc_extradata_header, data) +
                    sizeof(struct msm_vidc_roi_qp_payload));
                hdr->version = 1;
                hdr->type = MSM_VIDC_EXTRADATA_ROI_QP;
                hdr->data_size = sizeof(struct msm_vidc_roi_qp_payload);
                auto* roi = reinterpret_cast<struct msm_vidc_roi_qp_payload*>(hdr->data);
                roi->b_roi_info = 1;
                roi->mbi_info_size = 0;
                off += hdr->size;
            }
            auto* term = reinterpret_cast<struct msm_vidc_extradata_header*>(dst + off);
            std::memset(term, 0, sizeof(*term));
            term->size = sizeof(*term);
            term->type = MSM_VIDC_EXTRADATA_NONE;
            off += term->size;
            finalSlot.inputExtradata.syncEnd(/*forWrite=*/true);
            extraFd = finalSlot.inputExtradata.dmabufFd;
            extraPayloadLen = static_cast<uint32_t>(off);
            extraAllocLen = static_cast<uint32_t>(finalSlot.inputExtradata.size);
        }
        const uint32_t encTag1 = static_cast<uint32_t>(work->input.ordinal.frameIndex.peeku() + 1u);
        mInFlightWork.push_back(std::move(work));

        bool qOk = mV4l2.qBufOutput(freeIdx, qFd, 0, qLen, qLen, tsUs, v4l2Flags, encTag1,
                                    extraFd, extraPayloadLen, extraAllocLen);
        if (qOk && !mV4l2.isStreaming(V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE)) {
            qOk = mV4l2.streamOn(V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE);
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
        mDrainNoEosPending = false;
        if (!mInFlightWork.empty() && mInputConfigured &&
            mV4l2.isStreaming(V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE)) {
            if (mV4l2.sendStopCmd()) {
                mDrainNoEosActive = true;
            }
        }
    }
}

}  // namespace openc2
