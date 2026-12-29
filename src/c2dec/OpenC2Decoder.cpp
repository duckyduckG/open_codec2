/*
 * Copyright (C) 2026 Aman <duckyduckg65@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND.
 * See LICENSE for the full license text.
 */

// Feed compressed work to Venus and return decoded frames to the output pool.

#define LOG_TAG "OpenC2Decoder"

#include "OpenC2Decoder.h"

#include <C2Buffer.h>
#include <C2Config.h>
#include <C2PlatformSupport.h>
#include <linux/dma-buf.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/stat.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstring>

#include "OpenC2BufferAlignment.h"
#include "OpenC2Caps.h"
#include "OpenC2ColorUtils.h"
#include "OpenC2Perf.h"
#include "OpenC2Gralloc.h"
#include "OpenC2VendorXML.h"

namespace openc2 {

namespace {

// CCodec sends an untracked signal when the decoder pipeline pauses.
// Returning C2_OK makes it request more input and queue the signal again.
bool IsPauseSignal(const C2Work& work) {
    return work.input.flags == C2FrameData::FLAG_DROP_FRAME &&
           work.input.buffers.empty() && work.input.configUpdate.empty() &&
           work.input.infoBuffers.empty();
}

static constexpr uint32_t kDefaultInputSlots = 8;
static constexpr uint32_t kMinCaptureSlotTable = 32;  // Enough V4L2 slots so all BufferQueue pooled inodes pin 1:1 without eviction
static constexpr uint32_t kCaptureSlotHeadroom = 20;  // Extra V4L2 slots above minCap for BufferQueue + SurfaceFlinger + RBR pool
static constexpr uint32_t kCaptureActiveHeadroom = 1; // Concurrent buffers queued above minCap (instant wake on C2Buffer destroy)
static constexpr uint32_t kMaxCaptureSlots = 64;      // Matches 5.4 MAX_NUM_OUTPUT_BUFFERS (supports batching + DPB)
static constexpr int kFlushTimeoutMs = 2000;

static bool ConvertLengthPrefixedNals(uint8_t* data, size_t size) {
    // Validate the complete access unit before overwriting any length fields.
    for (size_t pos = 0; pos < size;) {
        if (size - pos < 4) return false;
        const uint32_t length = (uint32_t{data[pos]} << 24) |
                                (uint32_t{data[pos + 1]} << 16) |
                                (uint32_t{data[pos + 2]} << 8) | data[pos + 3];
        if (length == 0 || length > size - pos - 4) return false;
        pos += 4 + static_cast<size_t>(length);
    }
    for (size_t pos = 0; pos < size;) {
        const uint32_t length = (uint32_t{data[pos]} << 24) |
                                (uint32_t{data[pos + 1]} << 16) |
                                (uint32_t{data[pos + 2]} << 8) | data[pos + 3];
        data[pos] = data[pos + 1] = data[pos + 2] = 0;
        data[pos + 3] = 1;
        pos += 4 + static_cast<size_t>(length);
    }
    return true;
}

static uint64_t GetDmabufInode(int fd) {
    if (fd < 0) return 0;
    struct stat st {};
    if (::fstat(fd, &st) == 0 && st.st_ino != 0) {
        return static_cast<uint64_t>(st.st_ino);
    }
    return 0;
}
}  // namespace

OpenC2Decoder::OpenC2Decoder(const CodecDescriptor& desc,
                           c2_node_id_t id,
                           std::shared_ptr<OpenC2Interface> intfHelper)
    : mDesc(desc),
      mIntfHelper(std::move(intfHelper)),
      mIntf(std::make_shared<OpenC2ComponentInterface>(desc.c2Name, id, mIntfHelper)),
      mConfigGuard(std::make_shared<CallbackGuard>()) {
    mConfigGuard->owner = this;
    mIntf->setOnConfigCallback([guard = mConfigGuard]() {
        std::lock_guard<std::mutex> glk(guard->lock);
        if (!guard->owner) return;
        auto* self = guard->owner;
        std::lock_guard<std::mutex> lk(self->mLock);
        self->mControlsDirty = true;
        self->mPoolRetry.reset();
        self->mAllocRetryTimedOut = false;
        self->mLastInputQueueTime = std::chrono::steady_clock::now();
        self->notifyWorkerLocked();
    });
}

OpenC2Decoder::~OpenC2Decoder() {
    if (mIntf) {
        mIntf->setOnConfigCallback(nullptr);
    }
    if (mConfigGuard) {
        std::lock_guard<std::mutex> glk(mConfigGuard->lock);
        mConfigGuard->owner = nullptr;
    }
    release();
}

std::shared_ptr<C2ComponentInterface> OpenC2Decoder::intf() {
    return mIntf;
}

c2_status_t OpenC2Decoder::setListener_vb(
        const std::shared_ptr<Listener>& listener,
        c2_blocking_t) {
    std::lock_guard<std::mutex> lk(mLock);
    if (mState == State::RELEASED) return C2_BAD_STATE;
    mListener = listener;
    return C2_OK;
}

c2_status_t OpenC2Decoder::announce_nb(const std::vector<C2WorkOutline>&) {
    return C2_OMITTED;
}

c2_status_t OpenC2Decoder::start() {
    std::unique_lock<std::mutex> lk(mLock);
    if (mState == State::RELEASED || mState == State::RUNNING) {
        return C2_BAD_STATE;
    }

    mDebug.start(mDesc.isSecure);
    ++mPoolEpoch;
    mOutstandingOutputs = 0;
    mInputPaused = false;
    mHwError = false;
    mFlushing = false;
    mEosReached = false;
    mHasPendingNonEmptyEos = false;
    mDrainNoEosPending = false;
    mDrainNoEosActive = false;
    mLastRenderTimestampUs = -1;
    mFlushDoneMask = 0;
    mInReconfig = false;
    mReconfigPending = false;
    mEmitConfigOnNextFrame = true;
    mEmitColorOnNextFrame = true;
    mLeadingCorruptDropped = 0;
    mFetchFailedHard = false;
    mPoolRetry.reset();
    mAllocRetryTimedOut = false;
    mLastInputQueueTime = std::chrono::steady_clock::now();
    mHasLastHdrStatic = false;
    mClientPixFmt = mIntfHelper->getPixelFormat();
    mNextTag = 0;
    mTagToFrameIndex.clear();
    dropAllDpbRefsLocked();
    mBlockPool.reset();
    mBlockPoolId = UINT64_MAX;
    mInputEverQueued = false;
    mWorkerStop = false;

    if (!initV4l2Locked()) {
        teardownV4l2Locked(lk);
        return C2_CORRUPTED;
    }

    mState = State::RUNNING;
    mWorkerThread = std::thread(&OpenC2Decoder::workerLoop, this);
    OPENC2_INFO("[%s] started (%ux%u, v4l2Fmt=%s(0x%x), halFmt=%s(0x%x), in=%u, out=%u, planes=%u, secure=%d)",
          mDesc.c2Name.c_str(), mOutWidth, mOutHeight,
          V4l2Device::V4l2PixFmtName(mOutV4l2Fmt), mOutV4l2Fmt,
          V4l2Device::HalPixFmtName(mOutHalFormat), mOutHalFormat,
          mOutputBufCount, mCaptureBufCount, mCaptureNumPlanes, mDesc.isSecure ? 1 : 0);
    return C2_OK;
}

c2_status_t OpenC2Decoder::stop() {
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
    mInFlightOrder.clear();
    mTagToFrameIndex.clear();
    mPendingEosWork.reset();
    mBlockPool.reset();
    mBlockPoolId = UINT64_MAX;
    mInputEverQueued = false;
    mPeakDelayRate = 0;
    mIntfHelper->resetOutputDelay();
    mState = State::STOPPED;
    OPENC2_INFO("[%s] stopped", mDesc.c2Name.c_str());
    return C2_OK;
}

c2_status_t OpenC2Decoder::reset() {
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
    mInFlightOrder.clear();
    mTagToFrameIndex.clear();
    mPendingEosWork.reset();
    mBlockPool.reset();
    mBlockPoolId = UINT64_MAX;
    mInputEverQueued = false;
    mPeakDelayRate = 0;
    mIntfHelper->resetOutputDelay();
    mState = State::STOPPED;
    return C2_OK;
}

c2_status_t OpenC2Decoder::release() {
    if (mIntf) {
        mIntf->setOnConfigCallback(nullptr);
    }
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
    mInFlightOrder.clear();
    mTagToFrameIndex.clear();
    mPendingEosWork.reset();
    mBlockPool.reset();
    mBlockPoolId = UINT64_MAX;
    mInputEverQueued = false;
    mPeakDelayRate = 0;
    mIntfHelper->resetOutputDelay();
    mListener.reset();
    mState = State::RELEASED;
    return C2_OK;
}

c2_status_t OpenC2Decoder::queue_nb(std::list<std::unique_ptr<C2Work>>* const items) {
    if (!items) return C2_BAD_VALUE;
    std::lock_guard<std::mutex> lk(mLock);
    if (mState != State::RUNNING || mWorkerStop) return C2_BAD_STATE;
    if (mHwError) return C2_CORRUPTED;
    if (std::any_of(items->begin(), items->end(), [](const auto& work) { return !work; })) {
        return C2_BAD_VALUE;
    }
    if (items->empty()) return C2_OK;
    bool hasInput = false;
    while (!items->empty()) {
        const bool wasPaused = mInputPaused;
        mInputPaused = IsPauseSignal(*items->front());
        if (wasPaused != mInputPaused) {
            mDebug.event(*this, mInputPaused ? "pause" : "resume");
            // CCodec can return Surface slots while pausing input without
            // another local buffer callback. Retry submitted work promptly
            // once per transition, then let the ordinary backoff take over.
            if (mInputPaused && !mInFlightWork.empty() && mBlockPool &&
                mBlockPool->getAllocatorId() == android::C2PlatformAllocatorStore::BUFFERQUEUE &&
                mPoolRetry.failures() && !mPoolRetry.isDetached()) {
                mAllocRetryTimedOut = false;
                mLastInputQueueTime = std::chrono::steady_clock::now();
                mPoolRetry.reset();
            }
        }
        hasInput |= !mInputPaused;
        mPendingWork.push_back(std::move(items->front()));
        items->pop_front();
    }
    if (hasInput) {
        mInputEverQueued = true;
        mAllocRetryTimedOut = false;
        mLastInputQueueTime = std::chrono::steady_clock::now();
        mPoolRetry.inputQueued(mLastInputQueueTime);
    }
    notifyWorkerLocked();
    return C2_OK;
}

c2_status_t OpenC2Decoder::flush_sm(
        flush_mode_t mode,
        std::list<std::unique_ptr<C2Work>>* const flushedWork) {
    if (mode != FLUSH_COMPONENT && mode != FLUSH_CHAIN) {
        return C2_OMITTED;
    }
    // RAII unique_lock guarantees unlock on every exit path.
    std::unique_lock<std::mutex> lk(mLock);
    if (mState != State::RUNNING || mWorkerStop) return C2_BAD_STATE;
    if (mHwError) return C2_CORRUPTED;

    ++mPoolEpoch;
    mOutstandingOutputs = 0;
    mInputPaused = false;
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
                s.inUseByDriver = false;
                s.assignedInode = 0;
                s.heldC2Buf.reset();
                s.stagingInput.reset();
                s.tag = 0;
                s.isCodecConfig = false;
                s.isEosOnly = false;
            }
            for (auto& s : mCaptureSlots) {
                if (s.importedHandle) {
                    OpenC2Gralloc::Get().freeImportedBuffer(s.importedHandle);
                    s.importedHandle = nullptr;
                }
                s.block.reset();
                s.stagingCapture.reset();
                s.dmabufFd = -1;
                s.inUseByDriver = false;
                s.assignedInode = 0;
            }
            // Mainline qcom-venus vdec_start_capture() no-ops when !inst->streamon_out;
            // defer STREAMON(CAPTURE) until STREAMON(OUTPUT) succeeds on the next input.
            mMainlineCaptureNeedsStreamOn = true;
            mPendingStopCmd = false;
        } else {
        // msm_vidc only transitions Venus FW to START state once BOTH ports
        // have called STREAMON. Sending V4L2_CMD_FLUSH when only CAPTURE is streaming
        // (e.g. start() -> flush() before first input) triggers FW vDec_Flush(899) state error.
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
            OPENC2_WARN("[%s] Flush fallback: cycling STREAMOFF/STREAMON to reclaim buffers",
                  mDesc.c2Name.c_str());
            const bool outputStopped = mV4l2.streamOff(V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE);
            const bool captureStopped = mV4l2.streamOff(V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE);
            if (!outputStopped || !captureStopped) {
                mFlushing = false;
                lk.unlock();
                onV4l2FatalError(V4L2_EVENT_MSM_VIDC_SYS_ERROR);
                return C2_CORRUPTED;
            }
            for (auto& s : mOutputSlots) {
                s.inUseByDriver = false;
                s.assignedInode = 0;
                s.heldC2Buf.reset();
                s.tag = 0;
                s.isCodecConfig = false;
                s.isEosOnly = false;
            }
            for (auto& s : mCaptureSlots) {
                if (s.importedHandle) {
                    OpenC2Gralloc::Get().freeImportedBuffer(s.importedHandle);
                    s.importedHandle = nullptr;
                }
                s.block.reset();
                s.dmabufFd = -1;
                s.inUseByDriver = false;
                s.assignedInode = 0;
                recycleExtradataLocked(s.extradata);
            }
            if (!mV4l2.streamOn(V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE)) {
                mFlushing = false;
                lk.unlock();
                onV4l2FatalError(V4L2_EVENT_MSM_VIDC_SYS_ERROR);
                return C2_CORRUPTED;
            }
        }
        }
    }

    // Release temporary staging allocations across seeks/flushes to reduce idle RSS.
    for (auto& s : mOutputSlots) {
        if (!s.inUseByDriver) s.stagingInput.reset();
    }
    for (auto& s : mCaptureSlots) {
        if (!s.inUseByDriver) s.stagingCapture.reset();
    }

    auto collect = [&](std::unique_ptr<C2Work> w) {
        if (flushedWork && w) flushedWork->push_back(std::move(w));
    };
    for (uint64_t key : mInFlightOrder) {
        auto it = mInFlightWork.find(key);
        if (it != mInFlightWork.end()) {
            collect(std::move(it->second));
            mInFlightWork.erase(it);
        }
    }
    mInFlightOrder.clear();
    for (auto& kv : mInFlightWork) {
        collect(std::move(kv.second));
    }
    mInFlightWork.clear();
    mTagToFrameIndex.clear();
    if (mPendingEosWork) {
        collect(std::move(mPendingEosWork));
    }
    while (!mPendingWork.empty()) {
        collect(std::move(mPendingWork.front()));
        mPendingWork.pop_front();
    }
    mEosReached = false;
    mHasPendingNonEmptyEos = false;
    mLastRenderTimestampUs = -1;
    mLeadingCorruptDropped = 0;
    mFetchFailedHard = false;
    mPoolRetry.reset();
    mAllocRetryTimedOut = false;
    mLastInputQueueTime = std::chrono::steady_clock::now();
    mCaptureStash.clear([](native_handle_t* h) {
        OpenC2Gralloc::Get().freeImportedBuffer(h);
    });
    dropAllDpbRefsLocked();

    constexpr uint32_t kBothPorts = V4L2_CMD_FLUSH_OUTPUT | V4L2_CMD_FLUSH_CAPTURE;
    if (!mV4l2.isStreaming(V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE) ||
        (mFlushDoneMask & kBothPorts) == kBothPorts) {
        applyTimestampReorderLocked();
    }

    mFlushing = false;
    mDrainNoEosPending = false;
    mDrainNoEosActive = false;
    notifyWorkerLocked();
    return C2_OK;
}

c2_status_t OpenC2Decoder::drain_nb(drain_mode_t mode) {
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
    mAllocRetryTimedOut = false;
    mLastInputQueueTime = std::chrono::steady_clock::now();
    notifyWorkerLocked();
    return C2_OK;
}

// --- V4L2 Poll Thread Callbacks ---

void OpenC2Decoder::onV4l2OutputDq(const V4l2DqBufEvent& ev) {
    std::list<std::unique_ptr<C2Work>> doneList;
    std::shared_ptr<Listener> listener;

    {
        std::lock_guard<std::mutex> lk(mLock);
        if (ev.index >= mOutputSlots.size()) return;
        auto& slot = mOutputSlots[ev.index];
        const bool wasCsd = slot.isCodecConfig;
        const uint64_t frameIdx = slot.frameIndex;
        const uint32_t slotTag = slot.tag;

        // Release input C2Buffer from in-flight work immediately when Venus DQBUFs the OUTPUT port
        // so encrypted input pool buffers recycle without waiting for DPB reordering / CAPTURE DQBUF.
        auto inflightIt = mInFlightWork.find(frameIdx);
        if (inflightIt != mInFlightWork.end()) {
            inflightIt->second->input.buffers.clear();
        }

        slot.heldC2Buf.reset();
        slot.tag = 0;
        slot.isCodecConfig = false;
        slot.isEosOnly = false;
        slot.inUseByDriver = false;

        // Complete CSD-only work or hardware-dropped/unsupported input frames immediately
        // so they never linger in mInFlightWork and freeze the pipeline.
        // Note: do NOT drop
        // mInFlightWork on V4L2_BUF_FLAG_DATA_CORRUPT here because Venus still produces a
        // matching CAPTURE buffer carrying tag1 (handled cleanly in onV4l2CaptureDq).
        const bool inputUnsupported = (ev.flags & V4L2_BUF_INPUT_UNSUPPORTED) != 0;
        const bool inputRejected =
            (ev.flags & (V4L2_BUF_FLAG_ERROR |
                         V4L2_BUF_INPUT_UNSUPPORTED)) != 0;

        if ((wasCsd || inputRejected) && !mFlushing && !mWorkerStop) {
            if (inputRejected) {
                OPENC2_WARN("[%s] Input frame %llu rejected by driver (flags=0x%x)",
                      mDesc.c2Name.c_str(), static_cast<unsigned long long>(frameIdx), ev.flags);
            }
            if (slotTag != 0) mTagToFrameIndex.erase(slotTag);
            auto it = mInFlightWork.find(frameIdx);
            if (it != mInFlightWork.end()) {
                auto work = std::move(it->second);
                mInFlightWork.erase(it);
                auto ordIt = std::find(mInFlightOrder.begin(), mInFlightOrder.end(), frameIdx);
                if (ordIt != mInFlightOrder.end()) mInFlightOrder.erase(ordIt);
                if (work->worklets.empty()) work->worklets.emplace_back(new C2Worklet());
                work->worklets.front()->output.ordinal = work->input.ordinal;
                uint32_t outFlags = inputRejected ? C2FrameData::FLAG_DROP_FRAME : 0u;
                if (wasCsd && (work->input.flags & C2FrameData::FLAG_END_OF_STREAM) != 0) {
                    outFlags |= C2FrameData::FLAG_END_OF_STREAM;
                    mHasPendingNonEmptyEos = false;
                }
                work->worklets.front()->output.flags = static_cast<C2FrameData::flags_t>(outFlags);
                work->workletsProcessed = 1u;
                work->result = inputUnsupported ? C2_CORRUPTED : C2_OK;
                doneList.push_back(std::move(work));
                listener = mListener;
            }
        }
        if (mFlushing) mFlushCv.notify_all();
        notifyWorkerLocked();
        if (inputUnsupported && !mFlushing && !mWorkerStop) {
            // Defer fatal error callback outside mLock below.
            mHwError = true;
            listener = mListener;
            mFlushCv.notify_all();
        }
    }

    if (!doneList.empty() && listener) {
        listener->onWorkDone_nb(shared_from_this(), std::move(doneList));
    }
    if ((ev.flags & V4L2_BUF_INPUT_UNSUPPORTED) != 0 && listener) {
        listener->onError_nb(shared_from_this(), C2_CORRUPTED);
    }
}

void OpenC2Decoder::onV4l2CaptureDq(const V4l2DqBufEvent& ev) {
    std::list<std::unique_ptr<C2Work>> doneList;
    bool captureFailed = false;
    std::shared_ptr<Listener> listener;

    {
        std::unique_lock<std::mutex> lk(mLock);
        if (ev.index >= mCaptureSlots.size()) {
            // Explicit error logging on invalid output buffer index.
            OPENC2_ERROR("[%s] Invalid capture buffer index=%u (count=%zu)",
                  mDesc.c2Name.c_str(), ev.index, mCaptureSlots.size());
            return;
        }
        auto& slot = mCaptureSlots[ev.index];
        std::shared_ptr<C2GraphicBlock> block = std::move(slot.block);
        native_handle_t* imported = slot.importedHandle;
        // A driver-owned slot cannot be reclaimed until DQBUF. Retire its
        // work normally, but never send an old producer slot to a new Surface.
        const uint64_t poolEpoch = slot.poolEpoch;
        const bool surfaceBound = slot.surfaceBound;
        mDebug.dequeue();
        if (surfaceBound && block) mDebug.block(*this, false, *block, ev.index);
        const int dqFd = slot.dmabufFd;
        const uint64_t dqInode = slot.assignedInode;
        const bool usedStaging = slot.usesStaging;
        slot.importedHandle = nullptr;
        slot.dmabufFd = -1;
        slot.usesStaging = false;
        if (!usedStaging) {
            slot.inUseByDriver = false;
        }

        if (mFlushing || mWorkerStop || mHwError || mState != State::RUNNING) {
            slot.inUseByDriver = false;
            recycleExtradataLocked(slot.extradata);
            if (imported) OpenC2Gralloc::Get().freeImportedBuffer(imported);
            if (mFlushing) mFlushCv.notify_all();
            notifyWorkerLocked();
            return;
        }

        // During port reconfiguration (pending or active), V4L2_BUF_FLAG_LAST marks end of
        // pre-reconfig buffers rather than end-of-stream.
        const bool isEos = !mInReconfig && !mReconfigPending &&
                           ((ev.flags & (V4L2_BUF_FLAG_LAST | V4L2_BUF_FLAG_EOS)) != 0);
        // Drop unprocessed output buffers whose input tag1 is 0 (non-EOS) on msm_vidc.
        // Mainline qcom-venus does not echo planes[0].reserved[] tags, so tag1 is always 0 there.
        const bool isUnprocessedTag0 =
            (!mV4l2.isMainlineVenus()) && (!isEos) && (ev.planes[0].tag1 == 0) && (mNextTag > 0);
        const bool isDropped = (!isEos) && (!isUnprocessedTag0) && (ev.planes[0].bytesused == 0);
        const bool hasData = (!isDropped) && (!isUnprocessedTag0) &&
                             (ev.planes[0].bytesused > 0) && (block != nullptr);

        // Parse Venus extradata (EXTRADATA_DEFAULT enabled on msm_vidc; unused on mainline Venus).
        // Reuse mScratchExtradata while preserving vector capacity across frames.
        auto hdr10PlusBuf = std::move(mScratchExtradata.hdr10Plus);
        auto hdrHistBuf = std::move(mScratchExtradata.hdrHistogram);
        hdr10PlusBuf.clear();
        hdrHistBuf.clear();
        mScratchExtradata = DecodedExtradata{};
        mScratchExtradata.hdr10Plus = std::move(hdr10PlusBuf);
        mScratchExtradata.hdrHistogram = std::move(hdrHistBuf);
        DecodedExtradata& ed = mScratchExtradata;
        if (hasData && ev.numPlanes >= 2 && ev.planes[1].bytesused > 0 && slot.extradata.vaddr) {
            size_t edLen = std::min<size_t>(ev.planes[1].bytesused, slot.extradata.size);
            slot.extradata.syncStart(/*forWrite=*/false);
            V4l2Device::ParseVenusExtradata(slot.extradata.vaddr, edLen, &ed);
            slot.extradata.syncEnd(/*forWrite=*/false);
        }
        recycleExtradataLocked(slot.extradata);

        // Interlaced H.264/MPEG-2 output handling:
        // when two fields merge into one frame (tag2 != 0 && tag2 != tag1), retire tag2's work.
        if (ev.planes[0].tag2 != 0 && ev.planes[0].tag2 != ev.planes[0].tag1 &&
            (mDesc.codecType == CodecType::AVC || mDesc.codecType == CodecType::MPEG2)) {
            auto tag2It = mTagToFrameIndex.find(ev.planes[0].tag2);
            if (tag2It != mTagToFrameIndex.end()) {
                const uint64_t key2 = tag2It->second;
                mTagToFrameIndex.erase(tag2It);
                auto w2It = mInFlightWork.find(key2);
                if (w2It != mInFlightWork.end()) {
                    auto w2 = std::move(w2It->second);
                    mInFlightWork.erase(w2It);
                    auto ord2 = std::find(mInFlightOrder.begin(), mInFlightOrder.end(), key2);
                    if (ord2 != mInFlightOrder.end()) mInFlightOrder.erase(ord2);
                    if (w2->worklets.empty()) w2->worklets.emplace_back(new C2Worklet());
                    w2->worklets.front()->output.ordinal = w2->input.ordinal;
                    w2->worklets.front()->output.flags = C2FrameData::FLAG_DROP_FRAME;
                    w2->workletsProcessed = 1u;
                    w2->result = C2_OK;
                    doneList.push_back(std::move(w2));
                    listener = mListener;
                }
            }
        }

        const bool isCorrupt =
            ((ev.flags & V4L2_BUF_FLAG_DATA_CORRUPT) != 0) || ed.dataCorrupt ||
            (mV4l2.isMainlineVenus() && hasData && (ev.flags & V4L2_BUF_FLAG_ERROR) != 0);
        // Only drop corrupt leading frames when qti-ext-dec-drop-corrupt is
        // explicitly enabled; otherwise deliver with FLAG_CORRUPT so adaptive switches keep 1:1 PTS.
        const bool dropLeadingCorrupt =
            hasData && isCorrupt && mIntfHelper->getDecDropCorrupt() &&
            (mLeadingCorruptDropped < 60u);
        if (hasData && !isCorrupt) {
            mLeadingCorruptDropped = 0;
        } else if (dropLeadingCorrupt) {
            ++mLeadingCorruptDropped;
        }

        bool cropChanged = mEmitConfigOnNextFrame;
        bool colorChanged = mEmitColorOnNextFrame;
        if (hasData && !dropLeadingCorrupt) {
            mEmitConfigOnNextFrame = false;
            mEmitColorOnNextFrame = false;
        }

        if (ed.hasCrop &&
            (ed.cropLeft != mCropLeft || ed.cropTop != mCropTop ||
             ed.cropWidth != mCropWidth || ed.cropHeight != mCropHeight)) {
            mCropLeft = ed.cropLeft;
            mCropTop = ed.cropTop;
            mCropWidth = ed.cropWidth;
            mCropHeight = ed.cropHeight;
            mIntfHelper->updateOutputCrop(mCropLeft, mCropTop, mCropWidth, mCropHeight);
            cropChanged = true;
        }

        const C2ColorAspectsStruct prevResolvedCa = mIntfHelper->getColorAspects();
        if (ed.hasColorAspects) {
            mIntfHelper->updateCodedColorAspects(ed.colorAspects);
        }

        // Merge bitstream HDR10 static SEI with existing/container metadata field-by-field
        // so non-IDR frames without SEI (or partial mastering/CLL SEI) never zero out prior values.
        C2HdrStaticMetadataStruct prevHdr {};
        bool hadPrevHdr = false;
        if (mHasLastHdrStatic) {
            prevHdr = mLastHdrStatic;
            hadPrevHdr = true;
        } else if (mIntfHelper->getHdrStaticOutput(&prevHdr)) {
            hadPrevHdr = true;
        }

        C2HdrStaticMetadataStruct effectiveHdr = prevHdr;
        bool hasEffectiveHdr = hadPrevHdr;
        bool hdrStaticChanged = false;
        if (ed.hasHdrStatic) {
            C2HdrStaticMetadataStruct merged =
                OpenC2ColorUtils::ResolveHdrStaticInfo(ed.hdrStatic, prevHdr, mDesc.codecType);
            if (OpenC2ColorUtils::HasHdrStaticInfo(merged)) {
                hdrStaticChanged = !hadPrevHdr ||
                                   !OpenC2ColorUtils::HdrStaticInfoEqual(merged, prevHdr);
                mLastHdrStatic = merged;
                mHasLastHdrStatic = true;
                effectiveHdr = merged;
                hasEffectiveHdr = true;
                if (hdrStaticChanged) {
                    mIntfHelper->updateHdrStaticOutput(merged);
                }
            }
        }

        // Resolve final color aspects and dataspace.
        C2ColorAspectsStruct resolvedCa = OpenC2ColorUtils::ResolveColorAspects(
            mIntfHelper->getCodedColorAspects(), mIntfHelper->getDefaultColorAspects(),
            mOutWidth, mOutHeight, mDesc.codecType);
        const bool is10BitOut =
#ifdef OPENC2_MAINLINE
            (mOutV4l2Fmt == V4L2_PIX_FMT_P010 || mOutV4l2Fmt == V4L2_PIX_FMT_QC10C);
#else
            (mOutV4l2Fmt == V4L2_PIX_FMT_NV12_TP10_UBWC ||
             mOutV4l2Fmt == V4L2_PIX_FMT_SDE_Y_CBCR_H2V2_P010_VENUS ||
             mOutV4l2Fmt == V4L2_PIX_FMT_P010 || mOutV4l2Fmt == V4L2_PIX_FMT_QC10C);
#endif
        if (is10BitOut &&
            (resolvedCa.transfer == C2Color::TRANSFER_ST2084 ||
             resolvedCa.transfer == C2Color::TRANSFER_HLG)) {
            if (resolvedCa.primaries != C2Color::PRIMARIES_BT2020) {
                resolvedCa.primaries = C2Color::PRIMARIES_BT2020;
            }
            if (resolvedCa.matrix != C2Color::MATRIX_BT2020 &&
                resolvedCa.matrix != C2Color::MATRIX_BT2020_CONSTANT) {
                resolvedCa.matrix = C2Color::MATRIX_BT2020;
            }
        }
        if (resolvedCa.range != prevResolvedCa.range ||
            resolvedCa.primaries != prevResolvedCa.primaries ||
            resolvedCa.transfer != prevResolvedCa.transfer ||
            resolvedCa.matrix != prevResolvedCa.matrix) {
            colorChanged = true;
        }
        const uint32_t resolvedDs = OpenC2ColorUtils::ColorAspectsToDataSpace(resolvedCa);
        if (colorChanged || cropChanged || ed.hasColorAspects) {
            mIntfHelper->updateOutputColorAspects(resolvedCa);
            mIntfHelper->updateOutputDataSpace(resolvedDs);
        }

        bool frameInterlaced = ed.isInterlaced;

        // Staging capture transfer (while slot.inUseByDriver remains true to prevent reuse):
        // 1. MPEG-2 IRIS1 PRIMARY NV12_UBWC -> CPU-readable linear NV12 via GPU C2D
        //    (handles both progressive and interlaced 2-field UBWC cleanly).
        // 2. VP8 IRIS1 linear NV12 +4KB guard-page staging -> client C2GraphicBlock memcpy.
        bool stagingTransferFailed = usedStaging && hasData && !dropLeadingCorrupt;
        if (usedStaging) {
            if (hasData && !dropLeadingCorrupt && imported &&
                ev.index < mCaptureSlots.size() && mCaptureSlots[ev.index].stagingCapture.valid()) {
                GraphicHandleInfo dstInfo {};
                if (OpenC2Gralloc::inspectPrivateHandle(imported, &dstInfo) && dstInfo.fd >= 0) {
                    if (mMpeg2UbwcToLinear) {
                        const int srcFd = mCaptureSlots[ev.index].stagingCapture.dmabufFd;
                        const uint32_t srcSize =
                            static_cast<uint32_t>(mCaptureSlots[ev.index].stagingCapture.size);
                        const uint32_t w = mOutWidth;
                        const uint32_t h = mOutHeight;
                        const bool isInt = frameInterlaced;
                        lk.unlock();
                        mDeinterlaceC2d.enableSecureContext(false);
                        bool cfgOk =
                            !mDeinterlaceC2d.needsYuvReconfig(w, h, isInt, /*srcUbwc=*/true) ||
                            mDeinterlaceC2d.configureUbwcNv12ToLinearNv12(w, h, isInt);
                        bool c2dOk = cfgOk && mDeinterlaceC2d.convertYuv(
                                                  srcFd, srcSize, dstInfo.fd, nullptr, dstInfo.size);
                        lk.lock();
                        if (mFlushing || mWorkerStop || mHwError || mInReconfig ||
                            mState != State::RUNNING) {
                            if (ev.index < mCaptureSlots.size()) {
                                mCaptureSlots[ev.index].inUseByDriver = false;
                            }
                            if (imported) OpenC2Gralloc::Get().freeImportedBuffer(imported);
                            if (mFlushing) mFlushCv.notify_all();
                            notifyWorkerLocked();
                            return;
                        }
                        if (poolEpoch != mPoolEpoch ||
                            mRequestedPoolId != mIntfHelper->getOutputPoolId()) {
                            // Pool switched mid-frame: fall through so C2Work retires with
                            // FLAG_DROP_FRAME and any attached EOS is still delivered.
                            stagingTransferFailed = true;
                        } else if (c2dOk) {
                            stagingTransferFailed = false;
                            if (isInt) frameInterlaced = false;
                        } else {
                            OPENC2_WARN("[%s] MPEG-2 UBWC->NV12 C2D conversion failed (%ux%u int=%d)",
                                  mDesc.c2Name.c_str(), w, h, isInt ? 1 : 0);
                        }
                    } else if (mCaptureSlots[ev.index].stagingCapture.vaddr) {
                        auto& stg = mCaptureSlots[ev.index].stagingCapture;
                        stg.syncStart(/*forWrite=*/false);
                        bool copiedPlanar = false;
                        if (mV4l2.isMainlineVenus() && mOutV4l2Fmt == V4L2_PIX_FMT_NV12 && block) {
                            C2GraphicView wv = block->map().get();
                            if (wv.error() == C2_OK) {
                                const C2PlanarLayout lay = wv.layout();
                                if (lay.type == C2PlanarLayout::TYPE_YUV &&
                                    lay.numPlanes >= 3 && wv.data()[0] && wv.data()[1] && wv.data()[2]) {
                                    const auto vLay = yuvLayout(mOutWidth, mOutHeight, Packing::Venus);
                                    const uint32_t srcStride = vLay.stride;
                                    const uint32_t srcScan = vLay.yRows;
                                    const auto* srcY = static_cast<const uint8_t*>(stg.vaddr);
                                    const auto* srcUV = srcY + static_cast<size_t>(srcStride) * srcScan;
                                    const uint32_t copyW = std::min(mOutWidth, wv.width());
                                    const uint32_t copyH = std::min(mOutHeight, wv.height());
                                    const auto& pY = lay.planes[C2PlanarLayout::PLANE_Y];
                                    const auto& pU = lay.planes[C2PlanarLayout::PLANE_U];
                                    const auto& pV = lay.planes[C2PlanarLayout::PLANE_V];
                                    if (pY.colInc == 1 &&
                                        static_cast<size_t>(srcStride) * (srcScan + (copyH + 1u) / 2u) <= stg.size) {
                                        for (uint32_t r = 0; r < copyH; ++r) {
                                            std::memcpy(wv.data()[C2PlanarLayout::PLANE_Y] +
                                                            static_cast<int64_t>(r) * pY.rowInc,
                                                        srcY + static_cast<size_t>(r) * srcStride, copyW);
                                        }
                                        const uint32_t uvW = (copyW + 1u) / 2u;
                                        const uint32_t uvH = (copyH + 1u) / 2u;
                                        const bool semiPlanarNv12 =
                                            (pU.colInc == 2 && pV.colInc == 2 &&
                                             wv.data()[C2PlanarLayout::PLANE_V] ==
                                                 wv.data()[C2PlanarLayout::PLANE_U] + 1 &&
                                             pU.rowInc == pV.rowInc);
                                        for (uint32_t r = 0; r < uvH; ++r) {
                                            const uint8_t* sRow = srcUV + static_cast<size_t>(r) * srcStride;
                                            if (semiPlanarNv12) {
                                                std::memcpy(wv.data()[C2PlanarLayout::PLANE_U] +
                                                                static_cast<int64_t>(r) * pU.rowInc,
                                                            sRow, uvW * 2u);
                                            } else {
                                                uint8_t* dU = wv.data()[C2PlanarLayout::PLANE_U] +
                                                              static_cast<int64_t>(r) * pU.rowInc;
                                                uint8_t* dV = wv.data()[C2PlanarLayout::PLANE_V] +
                                                              static_cast<int64_t>(r) * pV.rowInc;
                                                for (uint32_t c = 0; c < uvW; ++c) {
                                                    dU[static_cast<int64_t>(c) * pU.colInc] = sRow[c * 2u];
                                                    dV[static_cast<int64_t>(c) * pV.colInc] = sRow[c * 2u + 1u];
                                                }
                                            }
                                        }
                                        copiedPlanar = true;
                                        stagingTransferFailed = false;
                                    }
                                }
                            }
                        }
                        if (!copiedPlanar) {
                            const uint32_t copyLen = std::min<uint32_t>(
                                std::min<uint32_t>(mCapturePlane0Size, static_cast<uint32_t>(stg.size)),
                                dstInfo.size);
                            void* dstVa = ::mmap(nullptr, dstInfo.size, PROT_READ | PROT_WRITE,
                                                 MAP_SHARED, dstInfo.fd, 0);
                            if (dstVa != MAP_FAILED) {
                                struct dma_buf_sync dstSync {};
                                dstSync.flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE;
                                while (::ioctl(dstInfo.fd, DMA_BUF_IOCTL_SYNC, &dstSync) != 0 &&
                                       errno == EINTR) {}
                                std::memcpy(dstVa, stg.vaddr, copyLen);
                                dstSync.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE;
                                while (::ioctl(dstInfo.fd, DMA_BUF_IOCTL_SYNC, &dstSync) != 0 &&
                                       errno == EINTR) {}
                                stagingTransferFailed = false;
                                ::munmap(dstVa, dstInfo.size);
                            } else {
                                OPENC2_WARN("[%s] Staging mmap(dstFd=%d, size=%u) failed",
                                      mDesc.c2Name.c_str(), dstInfo.fd, dstInfo.size);
                            }
                        }
                        stg.syncEnd(/*forWrite=*/false);
                    }
                }
            }
            if (ev.index < mCaptureSlots.size()) {
                mCaptureSlots[ev.index].inUseByDriver = false;
            }
        }

        // Associate dequeued output buffers with their matching in-flight work items:
        // When qti-ext-dec-deinterlace == 1 and Venus outputs an interlaced linear NV12 frame,
        // run GPU C2D YUV-to-YUV bob deinterlace into a fresh graphic block and mark progressive.
        // Keep origImported alive separately so holdDpbRefLocked() always receives the exact
        // Venus capture handle (keeping dqFd open until RBR) even when block/imported are swapped.
        native_handle_t* origImported = imported;
        bool deinterlacedOut = false;
        if (hasData && !stagingTransferFailed && !dropLeadingCorrupt && frameInterlaced &&
            mIntfHelper->getDecDeinterlace() && mOutV4l2Fmt == V4L2_PIX_FMT_NV12 &&
            mBlockPool && origImported) {
            GraphicHandleInfo srcInfo {};
            if (OpenC2Gralloc::inspectPrivateHandle(origImported, &srcInfo) && srcInfo.fd >= 0) {
                const uint32_t w = mOutWidth;
                const uint32_t h = mOutHeight;
                const uint32_t fmt = mOutHalFormat;
                uint64_t usageBits = mDesc.isSecure
                                         ? (C2MemoryUsage::READ_PROTECTED |
                                            android::C2AndroidMemoryUsage::HW_CODEC_WRITE)
                                         : (mIntfHelper->getOutputUsage() |
                                            android::C2AndroidMemoryUsage::HW_CODEC_WRITE);
                if (!mDesc.isSecure && fmt == PixFmt::HAL_YCBCR_420_888) {
                    usageBits |= C2MemoryUsage::CPU_READ;
                }
                const C2MemoryUsage usage(usageBits);
                auto pool = mBlockPool;
                const bool isSecure = mDesc.isSecure;
                const uint32_t srcSize = (srcInfo.size > 0) ? srcInfo.size : mCapturePlane0Size;
                const uint32_t maxDeintRetries = std::max<uint32_t>(1u, mCaptureActiveLimit);

                std::shared_ptr<C2GraphicBlock> dstBlock;
                native_handle_t* dstImported = nullptr;
                GraphicHandleInfo dstInfo {};
                c2_status_t fst = C2_OK;
                for (uint32_t r = 0; r < maxDeintRetries; ++r) {
                    dstBlock.reset();
                    if (dstImported) {
                        OpenC2Gralloc::Get().freeImportedBuffer(dstImported);
                        dstImported = nullptr;
                    }
                    lk.unlock();
                    C2Fence fetchFence;
                    fst = pool->fetchGraphicBlock(w, h, fmt, usage, &dstBlock, &fetchFence);
                    if (fst == C2_OK && dstBlock && !fetchFence.ready()) {
                        fst = fetchFence.wait(kFenceWaitNs);
                    }
                    lk.lock();
                    if (mFlushing || mWorkerStop || mHwError || mInReconfig ||
                        mState != State::RUNNING) {
                        if (origImported) OpenC2Gralloc::Get().freeImportedBuffer(origImported);
                        if (mFlushing) mFlushCv.notify_all();
                        notifyWorkerLocked();
                        return;
                    }
                    if (poolEpoch != mPoolEpoch || pool != mBlockPool ||
                        mRequestedPoolId != mIntfHelper->getOutputPoolId()) {
                        // Pool switched mid-frame: abort deinterlace and fall through so the
                        // matched C2Work retires cleanly with FLAG_DROP_FRAME and EOS is preserved.
                        dstBlock.reset();
                        fst = C2_CANCELED;
                        break;
                    }
                    if (fst == C2_DUPLICATE) continue;
                    if (fst != C2_OK || !dstBlock) break;
                    dstImported = OpenC2Gralloc::Get().importGraphicHandle(dstBlock->handle(), &dstInfo);
                    if (!dstImported || dstInfo.fd < 0) {
                        fst = C2_CORRUPTED;
                        break;
                    }
                    const uint64_t dstIno = GetDmabufInode(dstInfo.fd);
                    if (isDpbReferencedLocked(dstIno)) {
                        if (mDpbStashedBlocks.size() < maxDeintRetries) {
                            DpbStashedBlock stBlock {};
                            stBlock.width = w;
                            stBlock.height = h;
                            stBlock.format = fmt;
                            stBlock.inode = dstIno;
                            stBlock.block = std::move(dstBlock);
                            stBlock.importedHandle = dstImported;
                            dstImported = nullptr;
                            mDpbStashedBlocks.push_back(std::move(stBlock));
                            continue;
                        }
                        fst = C2_BLOCKING;
                        break;
                    }
                    break;
                }

                bool deintOk = false;
                if (fst == C2_OK && dstBlock && dstImported && dstInfo.fd >= 0) {
                    lk.unlock();
                    mDeinterlaceC2d.enableSecureContext(isSecure);
                    bool cfgOk = !mDeinterlaceC2d.needsYuvReconfig(w, h, /*interlaced=*/true) ||
                                 mDeinterlaceC2d.configureYuvToYuv(w, h, /*interlaced=*/true);
                    if (cfgOk) {
                        const uint32_t dstSize = (dstInfo.size > 0) ? dstInfo.size : srcSize;
                        deintOk = mDeinterlaceC2d.convertYuv(
                            srcInfo.fd, srcSize, dstInfo.fd, nullptr, dstSize);
                    }
                    lk.lock();
                    if (mFlushing || mWorkerStop || mHwError || mInReconfig ||
                        mState != State::RUNNING || poolEpoch != mPoolEpoch ||
                        mRequestedPoolId != mIntfHelper->getOutputPoolId()) {
                        if (dstImported) OpenC2Gralloc::Get().freeImportedBuffer(dstImported);
                        if (origImported) OpenC2Gralloc::Get().freeImportedBuffer(origImported);
                        if (mFlushing) mFlushCv.notify_all();
                        notifyWorkerLocked();
                        return;
                    }
                }

                if (deintOk && dstBlock && dstImported) {
                    imported = dstImported;
                    block = std::move(dstBlock);
                    frameInterlaced = false;
                    deinterlacedOut = true;
                } else {
                    if (dstImported) {
                        OpenC2Gralloc::Get().freeImportedBuffer(dstImported);
                    }
                    OPENC2_WARN("[%s] Decoder C2D deinterlace fallback (fst=%d %ux%u); returning raw interlaced frame",
                          mDesc.c2Name.c_str(), fst, w, h);
                }
            }
        }

        if (hasData) {
            mIntfHelper->updateDecInterlace(frameInterlaced ? 1 : 0);
        }

        if (hasData && !stagingTransferFailed && imported) {
            float renderFps = mIntfHelper->getDecRenderFrameRate();
            const float maxDispHz = OpenC2ColorUtils::QueryMaxDisplayRefreshRateHz();
            if (renderFps > 0.0f && maxDispHz > 0.0f && renderFps > maxDispHz) {
                renderFps = maxDispHz;
            }
            const int64_t metaTsUs = ed.hasTimestamp ? ed.timestampUs : ev.timestampUs;
            OpenC2ColorUtils::WriteDecoderGrallocMetadata(
                imported, resolvedCa,
                hasEffectiveHdr ? &effectiveHdr : nullptr,
                ed.hasHdr10Plus ? &ed.hdr10Plus : nullptr,
                frameInterlaced, renderFps, metaTsUs, ev.index);
        }

        // If C2D deinterlace produced a separate output block, free its imported handle now;
        // origImported still owns the Venus capture buffer's dqFd for DPB reference tracking.
        if (deinterlacedOut && imported) {
            OpenC2Gralloc::Get().freeImportedBuffer(imported);
            imported = nullptr;
        }

        // Track Venus DPB references by (qbufFd -> inode + origImported) without pinning
        // C2GraphicBlock (so BufferQueue slots are never starved). Keeping origImported
        // open until RBR ensures Linux cannot reuse qbufFd for another buffer before
        // V4L2_EVENT_MSM_VIDC_RELEASE_BUFFER_REFERENCE arrives. If BufferQueue recycles
        // this inode while referenced, pumpCaptureLocked() stashes it aside and fetches
        // another free buffer instead of overwriting an active reference frame.
        if (hasData && !usedStaging && (ev.flags & V4L2_BUF_FLAG_READONLY) != 0 &&
            dqFd >= 0 && dqInode != 0 && origImported) {
            if (holdDpbRefLocked(dqFd, dqInode, origImported)) {
                origImported = nullptr;
            }
        }
        const bool stalePool = poolEpoch != mPoolEpoch ||
                               mRequestedPoolId != mIntfHelper->getOutputPoolId();
        // A Surface can change producers without replacing its C2BlockPool.
        // Return unused BufferQueue slots for a fresh dequeue after migration.
        if (isDropped && !stalePool && !usedStaging && block && origImported &&
            !surfaceBound &&
            !isDpbReferencedLocked(dqInode)) {
            CaptureBufferStash::Entry stEntry {};
            stEntry.width = mOutWidth;
            stEntry.height = mOutHeight;
            stEntry.format = mOutHalFormat;
            stEntry.inode = dqInode;
            stEntry.block = std::move(block);
            stEntry.importedHandle = origImported;
            origImported = nullptr;
            mCaptureStash.push(std::move(stEntry), [](native_handle_t* nh) {
                OpenC2Gralloc::Get().freeImportedBuffer(nh);
            });
        }
        if (origImported) {
            OpenC2Gralloc::Get().freeImportedBuffer(origImported);
            origImported = nullptr;
        }

        const int64_t frameTs = ed.hasTimestamp ? ed.timestampUs : ev.timestampUs;

        if (isDropped && !mInFlightWork.empty() &&
            (ev.planes[0].tag1 != 0 || (mV4l2.isMainlineVenus() && !mInFlightOrder.empty()))) {
            // Retire dropped / 0-byte non-EOS frames (e.g. VP9 invisible/alt-ref) immediately
            // so their C2Work never leaks in mInFlightWork until EOS.
            uint64_t dropKey = 0;
            bool haveDropKey = false;
            if (ev.planes[0].tag1 != 0) {
                auto tagIt = mTagToFrameIndex.find(ev.planes[0].tag1);
                if (tagIt != mTagToFrameIndex.end()) {
                    dropKey = tagIt->second;
                    mTagToFrameIndex.erase(tagIt);
                    haveDropKey = true;
                }
            } else if (mV4l2.isMainlineVenus() && !mInFlightOrder.empty()) {
                dropKey = mInFlightOrder.front();
                haveDropKey = true;
            }
            if (haveDropKey) {
                auto wIt = mInFlightWork.find(dropKey);
                if (wIt != mInFlightWork.end()) {
                    auto dropW = std::move(wIt->second);
                    mInFlightWork.erase(wIt);
                    auto ordIt = std::find(mInFlightOrder.begin(), mInFlightOrder.end(), dropKey);
                    if (ordIt != mInFlightOrder.end()) mInFlightOrder.erase(ordIt);
                    if (dropW->worklets.empty()) dropW->worklets.emplace_back(new C2Worklet());
                    dropW->worklets.front()->output.ordinal = dropW->input.ordinal;
                    dropW->worklets.front()->output.flags = C2FrameData::FLAG_DROP_FRAME;
                    dropW->workletsProcessed = 1u;
                    dropW->result = C2_OK;
                    doneList.push_back(std::move(dropW));
                    listener = mListener;
                }
            }
        }

        if (hasData || isEos) {
            // 1. Match & deliver decoded frame (if hasData) from mInFlightWork FIRST
            if (hasData && !mInFlightWork.empty()) {
                uint64_t matchedKey = 0;
                bool found = false;
                // (a) Match by non-zero Venus input tag.
                if (ev.planes[0].tag1 != 0) {
                    auto tagIt = mTagToFrameIndex.find(ev.planes[0].tag1);
                    if (tagIt != mTagToFrameIndex.end() && mInFlightWork.count(tagIt->second)) {
                        matchedKey = tagIt->second;
                        mTagToFrameIndex.erase(tagIt);
                        found = true;
                    }
                }
                // (b) Match by timestamp (B-frame reordering)
                if (!found) {
                    for (uint64_t key : mInFlightOrder) {
                        auto it = mInFlightWork.find(key);
                        if (it != mInFlightWork.end() &&
                            static_cast<int64_t>(it->second->input.ordinal.timestamp.peeku()) ==
                                frameTs) {
                            matchedKey = key;
                            found = true;
                            break;
                        }
                    }
                }
                // (c) Fallback to oldest in-flight work
                if (!found && !mInFlightOrder.empty()) {
                    matchedKey = mInFlightOrder.front();
                    found = true;
                }

                std::unique_ptr<C2Work> work;
                if (found) {
                    for (auto tit = mTagToFrameIndex.begin(); tit != mTagToFrameIndex.end();) {
                        if (tit->second == matchedKey) {
                            tit = mTagToFrameIndex.erase(tit);
                        } else {
                            ++tit;
                        }
                    }
                    auto it = mInFlightWork.find(matchedKey);
                    if (it != mInFlightWork.end()) {
                        work = std::move(it->second);
                        mInFlightWork.erase(it);
                    }
                    auto ordIt = std::find(mInFlightOrder.begin(), mInFlightOrder.end(), matchedKey);
                    if (ordIt != mInFlightOrder.end()) mInFlightOrder.erase(ordIt);
                }

                if (work) {
                    if (work->worklets.empty()) work->worklets.emplace_back(new C2Worklet());
                    auto& worklet = work->worklets.front();
                    worklet->output.ordinal = work->input.ordinal;
                    worklet->output.ordinal.timestamp = static_cast<uint64_t>(frameTs);
                    if ((surfaceBound && stalePool) || stagingTransferFailed || dropLeadingCorrupt ||
                        (!isEos && shouldDropForRenderRateLocked(frameTs))) {
                        // Preserve format and color changes for the next frame that is delivered.
                        if (cropChanged) mEmitConfigOnNextFrame = true;
                        if (colorChanged) mEmitColorOnNextFrame = true;
                        worklet->output.flags = C2FrameData::FLAG_DROP_FRAME;
                        work->workletsProcessed = 1u;
                        work->result = stagingTransferFailed ? C2_CORRUPTED : C2_OK;
                        doneList.push_back(std::move(work));
                        listener = mListener;
                    } else {
                    worklet->output.flags = static_cast<C2FrameData::flags_t>(
                        isCorrupt ? C2FrameData::FLAG_CORRUPT : 0);

                    C2Rect crop(mOutWidth, mOutHeight);
                    if (mCropWidth > 0 && mCropHeight > 0 &&
                        uint64_t{mCropLeft} + mCropWidth <= mOutWidth &&
                        uint64_t{mCropTop} + mCropHeight <= mOutHeight) {
                        crop = C2Rect(mCropWidth, mCropHeight).at(mCropLeft, mCropTop);
                    }
                    auto outBuf = C2Buffer::CreateGraphicBuffer(block->share(crop, C2Fence()));
                    if (outBuf) {
                        if (!stalePool) {
                            auto* weakHolder = new OutputRelease{shared_from_this(), poolEpoch};
                            if (outBuf->registerOnDestroyNotify(
                                    &OpenC2Decoder::OnOutputBufferDestroyed, weakHolder) != C2_OK) {
                                delete weakHolder;
                            } else {
                                ++mOutstandingOutputs;
                            }
                        }
                        // Attach per-buffer color/dataspace/HDR info so CCodecBufferChannel and
                        // SurfaceFlinger propagate HDR10/HLG/BT.2020 dataspace and metadata.
                        outBuf->setInfo(std::make_shared<C2StreamColorAspectsInfo::output>(
                            0u, resolvedCa.range, resolvedCa.primaries,
                            resolvedCa.transfer, resolvedCa.matrix));
                        outBuf->setInfo(std::make_shared<C2StreamDataSpaceInfo::output>(0u, resolvedDs));
                        if (hasEffectiveHdr) {
                            auto hdrBufInfo = std::make_shared<C2StreamHdrStaticInfo::output>(0u);
                            hdrBufInfo->mastering = effectiveHdr.mastering;
                            hdrBufInfo->maxCll = effectiveHdr.maxCll;
                            hdrBufInfo->maxFall = effectiveHdr.maxFall;
                            outBuf->setInfo(std::move(hdrBufInfo));
                        }
                        if (ed.hasHdr10Plus && !ed.hdr10Plus.empty()) {
                            auto h10pBufInfo =
                                C2StreamHdr10PlusInfo::output::AllocShared(ed.hdr10Plus.size(), 0u);
                            if (h10pBufInfo) {
                                std::memcpy(h10pBufInfo->m.value, ed.hdr10Plus.data(), ed.hdr10Plus.size());
                                outBuf->setInfo(std::move(h10pBufInfo));
                            }
                            auto hdrDynBufInfo =
                                C2StreamHdrDynamicMetadataInfo::output::AllocShared(ed.hdr10Plus.size(), 0u);
                            if (hdrDynBufInfo) {
                                hdrDynBufInfo->m.type_ = C2Config::HDR_DYNAMIC_METADATA_TYPE_SMPTE_2094_40;
                                std::memcpy(hdrDynBufInfo->m.data, ed.hdr10Plus.data(), ed.hdr10Plus.size());
                                outBuf->setInfo(std::move(hdrDynBufInfo));
                            }
                        }
                        mDebug.produced(work->input.ordinal.frameIndex.peeku());
                        worklet->output.buffers.push_back(std::move(outBuf));
                    }

                    if (cropChanged) {
                        worklet->output.configUpdate.push_back(
                            std::make_unique<C2StreamPictureSizeInfo::output>(
                                0u, mOutWidth, mOutHeight));
                        worklet->output.configUpdate.push_back(
                            std::make_unique<C2StreamCropRectInfo::output>(
                                0u, crop));
                        worklet->output.configUpdate.push_back(
                            std::make_unique<C2StreamPixelFormatInfo::output>(
                                0u, mOutHalFormat));
                        worklet->output.configUpdate.push_back(
                            std::make_unique<C2PortActualDelayTuning::output>(
                                mIntfHelper->getOutputDelay()));
                    }
                    if (colorChanged || cropChanged) {
                        worklet->output.configUpdate.push_back(
                            std::make_unique<C2StreamColorAspectsInfo::output>(
                                0u, resolvedCa.range, resolvedCa.primaries,
                                resolvedCa.transfer, resolvedCa.matrix));
                        worklet->output.configUpdate.push_back(
                            std::make_unique<C2StreamDataSpaceInfo::output>(0u, resolvedDs));
                        if (hasEffectiveHdr) {
                            auto hdr = std::make_unique<C2StreamHdrStaticInfo::output>(0u);
                            hdr->mastering = effectiveHdr.mastering;
                            hdr->maxCll = effectiveHdr.maxCll;
                            hdr->maxFall = effectiveHdr.maxFall;
                            worklet->output.configUpdate.push_back(std::move(hdr));
                        }
                    } else if (hdrStaticChanged && hasEffectiveHdr) {
                        auto hdr = std::make_unique<C2StreamHdrStaticInfo::output>(0u);
                        hdr->mastering = effectiveHdr.mastering;
                        hdr->maxCll = effectiveHdr.maxCll;
                        hdr->maxFall = effectiveHdr.maxFall;
                        worklet->output.configUpdate.push_back(std::move(hdr));
                    }
                    if (ed.hasHdr10Plus && !ed.hdr10Plus.empty()) {
                        auto h10p = C2StreamHdr10PlusInfo::output::AllocUnique(ed.hdr10Plus.size(), 0u);
                        if (h10p) {
                            std::memcpy(h10p->m.value, ed.hdr10Plus.data(), ed.hdr10Plus.size());
                            worklet->output.configUpdate.push_back(std::move(h10p));
                        }
                        auto hdrDyn = C2StreamHdrDynamicMetadataInfo::output::AllocUnique(
                            ed.hdr10Plus.size(), 0u);
                        if (hdrDyn) {
                            hdrDyn->m.type_ = C2Config::HDR_DYNAMIC_METADATA_TYPE_SMPTE_2094_40;
                            std::memcpy(hdrDyn->m.data, ed.hdr10Plus.data(), ed.hdr10Plus.size());
                            worklet->output.configUpdate.push_back(std::move(hdrDyn));
                        }
                    }

                    work->workletsProcessed = 1u;
                    work->result = C2_OK;
                    if (!isEos && (work->input.flags & C2FrameData::FLAG_END_OF_STREAM)) {
                        // Trailing 0-byte LAST/EOS CAPTURE buffer will finish this ordinal.
                        worklet->output.flags = static_cast<C2FrameData::flags_t>(
                            worklet->output.flags | C2FrameData::FLAG_INCOMPLETE);
                    }
                    doneList.push_back(std::move(work));
                    listener = mListener;
                    }
                }
            }

            // 2. On EOS: drain remaining orphaned in-flight works, then deliver mPendingEosWork.
            if (isEos) {
                const bool wasNoEosDrain = mDrainNoEosActive && !mPendingEosWork;
                if (!mInFlightOrder.empty()) {
                    OPENC2_DEBUG("[%s] %s reached (evFlags=0x%x bytes=%u tag1=%u) with %zu in-flight works",
                          mDesc.c2Name.c_str(), wasNoEosDrain ? "Drain(no-EOS)" : "EOS",
                          ev.flags, ev.planes[0].bytesused,
                          ev.planes[0].tag1, mInFlightOrder.size());
                }
                if (!wasNoEosDrain) {
                    mEosReached = true;
                }
                mDrainNoEosActive = false;
                for (uint64_t key : mInFlightOrder) {
                    auto it = mInFlightWork.find(key);
                    if (it != mInFlightWork.end()) {
                        auto orphan = std::move(it->second);
                        mInFlightWork.erase(it);
                        if (orphan->worklets.empty()) orphan->worklets.emplace_back(new C2Worklet());
                        orphan->worklets.front()->output.ordinal = orphan->input.ordinal;
                        orphan->worklets.front()->output.flags = C2FrameData::FLAG_DROP_FRAME;
                        orphan->workletsProcessed = 1u;
                        orphan->result = C2_OK;
                        doneList.push_back(std::move(orphan));
                        listener = mListener;
                    }
                }
                mInFlightOrder.clear();
                mInFlightWork.clear();
                mTagToFrameIndex.clear();

                if (wasNoEosDrain) {
                    captureFailed = !mV4l2.sendStartCmd();
                } else if (mPendingEosWork) {
                    mHasPendingNonEmptyEos = false;
                    auto eosW = std::move(mPendingEosWork);
                    if (eosW->worklets.empty()) eosW->worklets.emplace_back(new C2Worklet());
                    eosW->worklets.front()->output.ordinal = eosW->input.ordinal;
                    eosW->worklets.front()->output.flags = C2FrameData::FLAG_END_OF_STREAM;
                    eosW->workletsProcessed = 1u;
                    eosW->result = C2_OK;
                    doneList.push_back(std::move(eosW));
                    listener = mListener;
                } else if (!doneList.empty()) {
                    mHasPendingNonEmptyEos = false;
                    auto& lastOut = doneList.back()->worklets.front()->output;
                    lastOut.flags = static_cast<C2FrameData::flags_t>(
                        lastOut.flags | C2FrameData::FLAG_END_OF_STREAM);
                } else if (mHasPendingNonEmptyEos) {
                    // EOS was attached to the last non-empty input frame which already completed
                    // before Venus emitted this trailing 0-byte LAST/EOS CAPTURE buffer.
                    mHasPendingNonEmptyEos = false;
                    auto eosW = std::make_unique<C2Work>();
                    eosW->input.ordinal = mPendingNonEmptyEosOrdinal;
                    eosW->worklets.emplace_back(new C2Worklet());
                    eosW->worklets.front()->output.ordinal = mPendingNonEmptyEosOrdinal;
                    eosW->worklets.front()->output.flags = C2FrameData::FLAG_END_OF_STREAM;
                    eosW->workletsProcessed = 1u;
                    eosW->result = C2_OK;
                    doneList.push_back(std::move(eosW));
                    listener = mListener;
                }
            }
        }

        // An invisible frame may be the last queued slot. There is no
        // client buffer release callback for it.
        mAllocRetryTimedOut = false;
        notifyWorkerLocked();
    }

    if (!doneList.empty() && listener) {
        listener->onWorkDone_nb(shared_from_this(), std::move(doneList));
    }
    if (captureFailed) onV4l2FatalError(V4L2_EVENT_MSM_VIDC_SYS_ERROR);
}

void OpenC2Decoder::onV4l2PortReconfig(const V4l2ReconfigEvent& ev) {
    std::lock_guard<std::mutex> lk(mLock);
    mPoolRetry.reset();
    mAllocRetryTimedOut = false;
    mLastInputQueueTime = std::chrono::steady_clock::now();
    if (!ev.insufficient) {
        // Escalate SUFFICIENT to full reconfig if bit-depth or interlace changes the format.
        const uint32_t reqFmt = selectCaptureV4l2PixFmtLocked(ev.bitDepth, ev.picStruct);
        if (reqFmt != mOutV4l2Fmt) {
            mPendingReconfig = ev;
            mPendingReconfig.insufficient = true;
            mReconfigPending = true;
            notifyWorkerLocked();
            return;
        }
        if (ev.width > 0 && ev.height > 0 && (ev.width != mOutWidth || ev.height != mOutHeight)) {
            mOutWidth = ev.width;
            mOutHeight = ev.height;
            mIntfHelper->updateOutputSize(mOutWidth, mOutHeight);
            mEmitConfigOnNextFrame = true;
        }
        if (ev.cropWidth > 0 && ev.cropHeight > 0) {
            mCropLeft = ev.cropLeft;
            mCropTop = ev.cropTop;
            mCropWidth = ev.cropWidth;
            mCropHeight = ev.cropHeight;
            mIntfHelper->updateOutputCrop(mCropLeft, mCropTop, mCropWidth, mCropHeight);
            mEmitConfigOnNextFrame = true;
        }
        if (ev.fwMinCount > 0) {
            mCaptureActiveLimit =
                std::min<uint32_t>(mCaptureBufCount, ev.fwMinCount + kCaptureActiveHeadroom);
            updateOutputDelayLocked(ev.fwMinCount);
            mEmitConfigOnNextFrame = true;
        }
        notifyWorkerLocked();
        return;
    }
    mPendingReconfig = ev;
    mReconfigPending = true;
    notifyWorkerLocked();
}

void OpenC2Decoder::onV4l2EosEvent() {
    std::list<std::unique_ptr<C2Work>> doneList;
    std::shared_ptr<Listener> listener;
    bool captureFailed = false;
    {
        std::lock_guard<std::mutex> lk(mLock);
        if (mFlushing || mWorkerStop || mEosReached || !mV4l2.isMainlineVenus()) {
            return;
        }
        // If any CAPTURE buffer is still queued, vdec.c will return it with V4L2_BUF_FLAG_LAST.
        // Only complete EOS from V4L2_EVENT_EOS when CAPTURE is empty (next_buf_last path).
        for (const auto& s : mCaptureSlots) {
            if (s.inUseByDriver) {
                notifyWorkerLocked();
                return;
            }
        }
        const bool wasNoEosDrain = mDrainNoEosActive && !mPendingEosWork;
        if (!wasNoEosDrain) {
            mEosReached = true;
        }
        mDrainNoEosActive = false;
        for (uint64_t key : mInFlightOrder) {
            auto it = mInFlightWork.find(key);
            if (it != mInFlightWork.end()) {
                auto orphan = std::move(it->second);
                mInFlightWork.erase(it);
                if (orphan->worklets.empty()) orphan->worklets.emplace_back(new C2Worklet());
                orphan->worklets.front()->output.ordinal = orphan->input.ordinal;
                orphan->worklets.front()->output.flags = C2FrameData::FLAG_DROP_FRAME;
                orphan->workletsProcessed = 1u;
                orphan->result = C2_OK;
                doneList.push_back(std::move(orphan));
                listener = mListener;
            }
        }
        mInFlightOrder.clear();
        mInFlightWork.clear();
        mTagToFrameIndex.clear();

        if (wasNoEosDrain) {
            captureFailed = !mV4l2.sendStartCmd();
        } else if (mPendingEosWork) {
            mHasPendingNonEmptyEos = false;
            auto eosW = std::move(mPendingEosWork);
            if (eosW->worklets.empty()) eosW->worklets.emplace_back(new C2Worklet());
            eosW->worklets.front()->output.ordinal = eosW->input.ordinal;
            eosW->worklets.front()->output.flags = C2FrameData::FLAG_END_OF_STREAM;
            eosW->workletsProcessed = 1u;
            eosW->result = C2_OK;
            doneList.push_back(std::move(eosW));
            listener = mListener;
        } else if (mHasPendingNonEmptyEos) {
            mHasPendingNonEmptyEos = false;
            auto eosW = std::make_unique<C2Work>();
            eosW->input.ordinal = mPendingNonEmptyEosOrdinal;
            eosW->worklets.emplace_back(new C2Worklet());
            eosW->worklets.front()->output.ordinal = mPendingNonEmptyEosOrdinal;
            eosW->worklets.front()->output.flags = C2FrameData::FLAG_END_OF_STREAM;
            eosW->workletsProcessed = 1u;
            eosW->result = C2_OK;
            doneList.push_back(std::move(eosW));
            listener = mListener;
        }
        notifyWorkerLocked();
    }
    if (!doneList.empty() && listener) {
        listener->onWorkDone_nb(shared_from_this(), std::move(doneList));
    }
    if (captureFailed) onV4l2FatalError(V4L2_EVENT_MSM_VIDC_SYS_ERROR);
}

void OpenC2Decoder::onV4l2FlushDone(uint32_t flushFlags) {
    std::lock_guard<std::mutex> lk(mLock);
    mDebug.event(*this, "flush-done");
    mFlushDoneMask |= flushFlags;
    mFlushCv.notify_all();
    notifyWorkerLocked();
}

void OpenC2Decoder::onV4l2ReleaseBufferRef(int fd, uint32_t /*offset*/) {
    std::lock_guard<std::mutex> lk(mLock);
    mDebug.referenceReleased();
    releaseDpbRefLocked(fd);
    mAllocRetryTimedOut = false;
    notifyWorkerLocked();
}

void OpenC2Decoder::onV4l2ReleaseUnqueuedBuf(uint32_t index, int, int64_t) {
    std::lock_guard<std::mutex> lk(mLock);
    if (index < mCaptureSlots.size()) {
        auto& slot = mCaptureSlots[index];
        if (slot.inUseByDriver) {
            if (slot.importedHandle) {
                OpenC2Gralloc::Get().freeImportedBuffer(slot.importedHandle);
                slot.importedHandle = nullptr;
            }
            slot.block.reset();
            slot.dmabufFd = -1;
            slot.inUseByDriver = false;
            recycleExtradataLocked(slot.extradata);
            mAllocRetryTimedOut = false;
        }
    }
    notifyWorkerLocked();
}

void OpenC2Decoder::OnOutputBufferDestroyed(const C2Buffer*, void* arg) {
    std::unique_ptr<OutputRelease> release(static_cast<OutputRelease*>(arg));
    if (!release) return;
    if (auto self = release->decoder.lock()) {
        self->onOutputBufferReleased(release->epoch);
    }
}

void OpenC2Decoder::onOutputBufferReleased(uint64_t epoch) {
    std::lock_guard<std::mutex> lk(mLock);
    if (epoch != mPoolEpoch || mState != State::RUNNING || mWorkerStop || mHwError) return;
    mDebug.released();
    if (mOutstandingOutputs) --mOutstandingOutputs;
    mPoolRetry.released();
    mAllocRetryTimedOut = false;
    mLastInputQueueTime = std::chrono::steady_clock::now();
    notifyWorkerLocked();
}

void OpenC2Decoder::recycleExtradataLocked(OpenC2Alloc& ed) {
    if (!ed.valid()) return;
    const size_t maxPool = std::max<size_t>(mCaptureActiveLimit, 8u);
    if (mExtradataPool.size() < maxPool && ed.size >= mExtradataSize) {
        mExtradataPool.push_back(std::move(ed));
    } else {
        ed.reset();
    }
}

void OpenC2Decoder::onV4l2FatalError(uint32_t eventType) {
    std::shared_ptr<Listener> listener;
    {
        std::lock_guard<std::mutex> lk(mLock);
        if (mHwError) return;
        OPENC2_ERROR("[%s] Fatal V4L2 error event=0x%x", mDesc.c2Name.c_str(), eventType);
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

// --- Hardware Initialization, Port Reconfig, & Teardown ---

uint32_t OpenC2Decoder::selectCaptureV4l2PixFmtLocked(uint32_t bitDepth, uint32_t picStruct) const {
    if (mV4l2.isMainlineVenus()) {
        if (bitDepth == MSM_VIDC_BIT_DEPTH_10) {
#ifdef OPENC2_MAINLINE
            return V4L2_PIX_FMT_P010;
#else
            return mIntfHelper->getDecForceNonUbwc() ? V4L2_PIX_FMT_P010 : V4L2_PIX_FMT_QC10C;
#endif
        }
#ifdef OPENC2_MAINLINE
        return V4L2_PIX_FMT_NV12;
#else
        return (picStruct == MSM_VIDC_PIC_STRUCT_MAYBE_INTERLACED ||
                mIntfHelper->getDecForceNonUbwc())
                   ? V4L2_PIX_FMT_NV12
                   : V4L2_PIX_FMT_QC08C;
#endif
    }

#ifdef OPENC2_MAINLINE
    (void)picStruct;
    return (bitDepth == MSM_VIDC_BIT_DEPTH_10) ? V4L2_PIX_FMT_P010 : V4L2_PIX_FMT_NV12;
#else
    // Legacy firmware compatibility (configured via system_properties.xml):
    // negotiate PRIMARY NV12_UBWC and use C2D UBWC->NV12 for CPU-read clients.
    const auto& cfg = OpenC2VendorXML::Get();
    if ((mDesc.codecType == CodecType::MPEG2 && cfg.decMpeg2UbwcOnly()) ||
        (mDesc.codecType == CodecType::VP8 && cfg.decVp8LegacyOnly())) {
        return V4L2_PIX_FMT_NV12_UBWC;
    }

    const uint64_t outUsage = mIntfHelper->getOutputUsage();
    const uint32_t reqPixFmt = mClientPixFmt;
    // Non-surface clients (FrameDecoder / ByteBuffer / ImageReader) leave pixel-format at
    // HAL_PIXEL_FORMAT_YCbCr_420_888 (0x23) or request CPU_READ / VENUS_NV12; Surface
    // playback sets HAL_PIXEL_FORMAT_IMPLEMENTATION_DEFINED (0x22) -> UBWC.
    const bool wants8Bit = !mDesc.isSecure && reqPixFmt != PixFmt::VENUS_P010 &&
                           (reqPixFmt == PixFmt::HAL_YCBCR_420_888 ||
                            reqPixFmt == PixFmt::VENUS_NV12 ||
                            (outUsage & C2MemoryUsage::CPU_READ) != 0);
    const bool wantsLinear = !mDesc.isSecure &&
                             (wants8Bit || reqPixFmt == PixFmt::VENUS_P010 ||
                              mIntfHelper->getDecForceNonUbwc());

    if (bitDepth == MSM_VIDC_BIT_DEPTH_10) {
        if (wants8Bit) return V4L2_PIX_FMT_NV12;
        return wantsLinear ? V4L2_PIX_FMT_SDE_Y_CBCR_H2V2_P010_VENUS
                           : V4L2_PIX_FMT_NV12_TP10_UBWC;
    }
    // Interlaced streams use linear NV12 to avoid UBWC field instability.
    if (picStruct == MSM_VIDC_PIC_STRUCT_MAYBE_INTERLACED || wantsLinear) {
        return V4L2_PIX_FMT_NV12;
    }
    return V4L2_PIX_FMT_NV12_UBWC;
#endif
}

void OpenC2Decoder::updateOutputDelayLocked(uint32_t minimum) {
    mPeakDelayRate = std::max({mPeakDelayRate, DecoderDelayRate(mIntfHelper->getFrameRate()),
                               DecoderDelayRate(mIntfHelper->getOperatingRate())});
    mSurfaceBudget = EstimateDecoderOutputDelay(
        {minimum, mOutWidth, mOutHeight, mPeakDelayRate, 1, true,
         mDesc.isLowLatency || mIntfHelper->getLowLatency(), mIntfHelper->getThumbnailMode()});
    mIntfHelper->updateOutputDelay(mSurfaceBudget);
}

bool OpenC2Decoder::configureCapturePortLocked(uint32_t reqW, uint32_t reqH, uint32_t v4l2PixFmt) {
    // Only call S_FMT / REQBUFS when CAPTURE is not streaming.
    if (!mV4l2.streamOff(V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE)) return false;
    // Preserve existing extradata buffers across port reconfig to avoid reallocation churn.
    std::vector<OpenC2Alloc> reusableExtradata = std::move(mExtradataPool);
    mExtradataPool.clear();
    for (auto& s : mCaptureSlots) {
        if (s.extradata.valid()) {
            reusableExtradata.push_back(std::move(s.extradata));
        }
    }
    releaseCaptureSlotsLocked();
    mV4l2.reqBufs(V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, 0);

    struct v4l2_format capFmt {};
    if (!mV4l2.setFmt(V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, reqW, reqH, v4l2PixFmt, &capFmt)) {
        if (v4l2PixFmt != V4L2_PIX_FMT_NV12) {
            OPENC2_WARN("[%s] S_FMT(%s) failed; falling back to linear NV12",
                  mDesc.c2Name.c_str(), V4l2Device::V4l2PixFmtName(v4l2PixFmt));
            v4l2PixFmt = V4L2_PIX_FMT_NV12;
            if (!mV4l2.setFmt(V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, reqW, reqH, v4l2PixFmt, &capFmt)) {
                return false;
            }
        } else {
            return false;
        }
    }
    if (!mV4l2.getFmt(V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, &capFmt)) {
        return false;
    }

    mOutV4l2Fmt = capFmt.fmt.pix_mp.pixelformat;
    mOutHalFormat = V4l2Device::V4l2PixFmtToHalPixFmt(mOutV4l2Fmt);
    mMpeg2UbwcToLinear = false;
    // Allocate HAL_PIXEL_FORMAT_YCbCr_420_888 (0x23) for CPU-mappable flexible YUV clients
    // so gralloc backs it with linear NV12 and C2GraphicBlock::map() populates plane layout.
    const bool wantsFlexibleYuv =
        !mDesc.isSecure &&
        (mClientPixFmt == PixFmt::HAL_YCBCR_420_888 ||
         mClientPixFmt == PixFmt::VENUS_NV12 ||
         (mIntfHelper->getOutputUsage() & C2MemoryUsage::CPU_READ) != 0);
    const auto& cfg = OpenC2VendorXML::Get();
    const bool forceUbwcLinearReadback =
        (mDesc.codecType == CodecType::MPEG2 && cfg.decMpeg2UbwcOnly()) ||
        (mDesc.codecType == CodecType::VP8 && cfg.decVp8LegacyOnly());
    if (wantsFlexibleYuv && mOutV4l2Fmt == V4L2_PIX_FMT_NV12) {
        mOutHalFormat = PixFmt::HAL_YCBCR_420_888;
#ifndef OPENC2_MAINLINE
    } else if (wantsFlexibleYuv && forceUbwcLinearReadback &&
               mOutV4l2Fmt == V4L2_PIX_FMT_NV12_UBWC) {
        mMpeg2UbwcToLinear = true;
        mOutHalFormat = PixFmt::HAL_YCBCR_420_888;
#endif
    }
    mOutWidth = std::max<uint32_t>(reqW, capFmt.fmt.pix_mp.width);
    mOutHeight = std::max<uint32_t>(reqH, capFmt.fmt.pix_mp.height);
    mCapturePlane0Size = capFmt.fmt.pix_mp.plane_fmt[0].sizeimage;
    mCaptureNumPlanes = capFmt.fmt.pix_mp.num_planes;
    if (mCaptureNumPlanes < 1 || mCaptureNumPlanes > 2) return false;
    mExtradataSize = (mCaptureNumPlanes >= 2) ? capFmt.fmt.pix_mp.plane_fmt[1].sizeimage : 0u;
    mEosReached = false;

    uint32_t cl = 0, ct = 0, cw = reqW, ch = reqH;
    if (mV4l2.getCrop(V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, &cl, &ct, &cw, &ch) && cw > 0 && ch > 0) {
        mCropLeft = cl;
        mCropTop = ct;
        mCropWidth = cw;
        mCropHeight = ch;
    } else {
        mCropLeft = 0;
        mCropTop = 0;
        mCropWidth = reqW;
        mCropHeight = reqH;
    }

    int32_t minCap = 8;
    mV4l2.getCtrl(V4L2_CID_MIN_BUFFERS_FOR_CAPTURE, &minCap);
    const uint32_t driverMinimum = minCap > 0 ? static_cast<uint32_t>(minCap) : 8u;
    // Size the V4L2 slot table large enough (>= 32 / minCap + 20, up to 64) so each
    // BufferQueue graphic buffer keeps its own V4L2 slot and extradata buffer while capping
    // concurrently queued buffers to mCaptureActiveLimit = minCap + kCaptureActiveHeadroom.
    minCap = std::max<int32_t>(4, std::min<int32_t>(static_cast<int32_t>(kMaxCaptureSlots), minCap));
    uint32_t desired = std::min<uint32_t>(
        kMaxCaptureSlots,
        std::max<uint32_t>(kMinCaptureSlotTable,
                           static_cast<uint32_t>(minCap) + kCaptureSlotHeadroom));
    uint32_t actual = 0;
    if (!mV4l2.reqBufs(V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, desired, &actual) || actual == 0) {
        return false;
    }
    mCaptureBufCount = actual;
    mCaptureActiveLimit = std::min<uint32_t>(
        mCaptureBufCount, static_cast<uint32_t>(minCap) + kCaptureActiveHeadroom);
    mCaptureSlots.resize(mCaptureBufCount);

    // Return reusable extradata buffers to mExtradataPool (capped at activeLimit);
    // slots borrow an extradata buffer on QBUF and return it on DQBUF so surface swaps
    // never inflate extradata ION FDs across all 32..64 V4L2 slots.
    if (mCaptureNumPlanes == 2) {
        if (!mExtradataSize) return false;
        const size_t maxPool = std::max<size_t>(mCaptureActiveLimit, 8u);
        for (auto& ed : reusableExtradata) {
            if (mExtradataPool.size() >= maxPool) break;
            if (ed.valid() && ed.size >= mExtradataSize) {
                mExtradataPool.push_back(std::move(ed));
            }
        }
    }

    mV4l2.setCaptureNumPlanes(mCaptureNumPlanes);
    if (!mV4l2.streamOn(V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE)) {
        return false;
    }
    mMainlineCaptureNeedsStreamOn = false;
    if (mPendingStopCmd && mV4l2.isMainlineVenus() &&
        mV4l2.isStreaming(V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE)) {
        mPendingStopCmd = false;
        (void)mV4l2.sendStopCmd();
    }

    mIntfHelper->updateOutputSize(mOutWidth, mOutHeight);
    mIntfHelper->updateOutputCrop(mCropLeft, mCropTop, mCropWidth, mCropHeight);
    mIntfHelper->updateOutputPixelFormat(mOutHalFormat);
    updateOutputDelayLocked(driverMinimum);
    return true;
}

void OpenC2Decoder::releaseCaptureSlotsLocked() {
    mCaptureStash.clear([](native_handle_t* h) {
        OpenC2Gralloc::Get().freeImportedBuffer(h);
    });
    for (auto& s : mCaptureSlots) {
        if (s.importedHandle) {
            OpenC2Gralloc::Get().freeImportedBuffer(s.importedHandle);
            s.importedHandle = nullptr;
        }
        s.block.reset();
        s.stagingCapture.reset();
        s.extradata.reset();
        s.dmabufFd = -1;
        s.usesStaging = false;
        s.inUseByDriver = false;
    }
    mCaptureSlots.clear();
    mExtradataPool.clear();
    dropAllDpbRefsLocked();
}

bool OpenC2Decoder::holdDpbRefLocked(int fd, uint64_t inode, native_handle_t* importedHandle) {
    if (fd < 0 || inode == 0 || !importedHandle) return false;
    if (mEarlyReleasedRbrFds.erase(fd) > 0) {
        return false;
    }
    auto it = mDpbHeldRefs.find(fd);
    if (it != mDpbHeldRefs.end()) {
        const uint64_t prevInode = it->second.inode;
        if (it->second.importedHandle && it->second.importedHandle != importedHandle) {
            OpenC2Gralloc::Get().freeImportedBuffer(it->second.importedHandle);
        }
        it->second.importedHandle = importedHandle;
        it->second.seq = ++mDpbRefSeq;
        if (prevInode == inode) return true;
        auto cntIt = mDpbHeldInodeCounts.find(prevInode);
        if (cntIt != mDpbHeldInodeCounts.end()) {
            if (--cntIt->second == 0) {
                mDpbHeldInodeCounts.erase(cntIt);
                unblockDpbStashedInodeLocked(prevInode);
            }
        }
        it->second.inode = inode;
    } else {
        const size_t maxHeldRefs = std::max<size_t>(mCaptureBufCount, 32u);
        while (mDpbHeldRefs.size() >= maxHeldRefs) {
            auto oldestIt = mDpbHeldRefs.begin();
            for (auto scanIt = mDpbHeldRefs.begin(); scanIt != mDpbHeldRefs.end(); ++scanIt) {
                if (scanIt->second.seq < oldestIt->second.seq) {
                    oldestIt = scanIt;
                }
            }
            const uint64_t evictedInode = oldestIt->second.inode;
            if (oldestIt->second.importedHandle) {
                OpenC2Gralloc::Get().freeImportedBuffer(oldestIt->second.importedHandle);
            }
            mDpbHeldRefs.erase(oldestIt);
            auto cntIt = mDpbHeldInodeCounts.find(evictedInode);
            if (cntIt != mDpbHeldInodeCounts.end()) {
                if (--cntIt->second == 0) {
                    mDpbHeldInodeCounts.erase(cntIt);
                    unblockDpbStashedInodeLocked(evictedInode);
                }
            }
        }
        DpbHeldRef ref {};
        ref.inode = inode;
        ref.seq = ++mDpbRefSeq;
        ref.importedHandle = importedHandle;
        mDpbHeldRefs.emplace(fd, ref);
    }
    mDpbHeldInodeCounts[inode]++;
    return true;
}

bool OpenC2Decoder::isDpbReferencedLocked(uint64_t inode) const {
    return inode != 0 && mDpbHeldInodeCounts.find(inode) != mDpbHeldInodeCounts.end();
}

void OpenC2Decoder::unblockDpbStashedInodeLocked(uint64_t inode) {
    if (inode == 0 || isDpbReferencedLocked(inode)) return;
    for (auto stIt = mDpbStashedBlocks.begin(); stIt != mDpbStashedBlocks.end();) {
        if (stIt->inode == inode) {
            if (mBlockPool && mBlockPool->getAllocatorId() == android::C2PlatformAllocatorStore::BUFFERQUEUE) {
                OpenC2Gralloc::Get().freeImportedBuffer(stIt->importedHandle);
                stIt = mDpbStashedBlocks.erase(stIt);
                // The producer has a returned slot. Retry a fresh dequeue so
                // the framework can supply the current Surface generation.
                mPoolRetry.released();
                mDebug.returnedToSurface();
                continue;
            }
            CaptureBufferStash::Entry e {};
            e.width = stIt->width;
            e.height = stIt->height;
            e.format = stIt->format;
            e.inode = stIt->inode;
            e.block = std::move(stIt->block);
            e.importedHandle = stIt->importedHandle;
            mCaptureStash.push(std::move(e), [](native_handle_t* nh) {
                OpenC2Gralloc::Get().freeImportedBuffer(nh);
            });
            stIt = mDpbStashedBlocks.erase(stIt);
        } else {
            ++stIt;
        }
    }
}

void OpenC2Decoder::releaseDpbRefLocked(int fd) {
    if (fd < 0) return;
    auto it = mDpbHeldRefs.find(fd);
    if (it == mDpbHeldRefs.end()) {
        bool inFlightOnCapture = false;
        for (const auto& s : mCaptureSlots) {
            if (s.inUseByDriver && !s.usesStaging && s.dmabufFd == fd) {
                inFlightOnCapture = true;
                break;
            }
        }
        if (inFlightOnCapture && mEarlyReleasedRbrFds.size() < 64u) {
            mEarlyReleasedRbrFds.insert(fd);
        }
        return;
    }
    const uint64_t inode = it->second.inode;
    if (it->second.importedHandle) {
        OpenC2Gralloc::Get().freeImportedBuffer(it->second.importedHandle);
    }
    mDpbHeldRefs.erase(it);
    auto cntIt = mDpbHeldInodeCounts.find(inode);
    if (cntIt != mDpbHeldInodeCounts.end()) {
        if (--cntIt->second == 0) {
            mDpbHeldInodeCounts.erase(cntIt);
            unblockDpbStashedInodeLocked(inode);
        }
    }
}

void OpenC2Decoder::clearDpbStashedBlocksLocked() {
    for (auto& st : mDpbStashedBlocks) {
        if (st.importedHandle) {
            OpenC2Gralloc::Get().freeImportedBuffer(st.importedHandle);
            st.importedHandle = nullptr;
        }
        st.block.reset();
    }
    mDpbStashedBlocks.clear();
}

void OpenC2Decoder::dropAllDpbRefsLocked() {
    clearDpbStashedBlocksLocked();
    for (auto& kv : mDpbHeldRefs) {
        if (kv.second.importedHandle) {
            OpenC2Gralloc::Get().freeImportedBuffer(kv.second.importedHandle);
            kv.second.importedHandle = nullptr;
        }
    }
    mDpbHeldRefs.clear();
    mDpbHeldInodeCounts.clear();
    mEarlyReleasedRbrFds.clear();
}

bool OpenC2Decoder::shouldDropForRenderRateLocked(int64_t timestampUs) {
    const float fps = mIntfHelper->getDecRenderFrameRate();
    if (fps != mLastRenderRate) {
        mLastRenderRate = fps;
        mLastRenderTimestampUs = -1;
    }
    if (!(fps > 0.0f) || timestampUs < 0 ||
        mClientPixFmt != PixFmt::HAL_IMPL_DEFINED ||
        (mIntfHelper->getOutputUsage() & C2MemoryUsage::CPU_READ) != 0) {
        return false;
    }
    if (mLastRenderTimestampUs < 0 || timestampUs < mLastRenderTimestampUs) {
        mRenderRateAnchorUs = timestampUs;
        mLastRenderBucket = -1;
    }
    mLastRenderTimestampUs = timestampUs;
    const double elapsed = static_cast<double>(timestampUs - mRenderRateAnchorUs);
    const auto bucket = static_cast<int64_t>(std::floor((elapsed + 10.0) * fps / 1000000.0));
    if (bucket == mLastRenderBucket) return true;
    mLastRenderBucket = bucket;
    return false;
}

void OpenC2Decoder::applyTimestampReorderLocked() {
#ifdef OPENC2_MAINLINE
    return;
#else
    if (!mV4l2.isOpen()) return;
    constexpr uint32_t kTimestampReorderControl = V4L2_CID_MPEG_VIDC_VIDEO_DISABLE_TIMESTAMP_REORDER;
    const int32_t requestedDisable =
            (mDecodeOrderActive || !mIntfHelper->getDecTimestampReorder()) ? 1 : 0;
    if (mLastTimestampReorderDisable < 0) {
        int32_t currentDisable = 0;
        if (mV4l2.getCtrl(kTimestampReorderControl, &currentDisable)) {
            mLastTimestampReorderDisable = currentDisable;
        } else if (!mDecodeOrderActive) {
            return;
        }
    }
    if (requestedDisable != mLastTimestampReorderDisable &&
        mV4l2.setCtrl(kTimestampReorderControl, requestedDisable)) {
        mLastTimestampReorderDisable = requestedDisable;
    }
#endif
}

void OpenC2Decoder::applyDynamicControlsLocked() {
    if (!mV4l2.isOpen()) return;
    if (mV4l2.isMainlineVenus()) {
        const float fps = mIntfHelper->getFrameRate();
        if (fps > 0.0f && fps != mLastFrameRate && mV4l2.setFrameRate(fps)) {
            mLastFrameRate = fps;
        }
        return;
    }
#ifndef OPENC2_MAINLINE
    applyTimestampReorderLocked();

    const int32_t v4l2Prio = (mIntfHelper->getPriority() < 0) ? 0 : 1;
    if (v4l2Prio != mLastV4l2Priority &&
        mV4l2.setCtrl(V4L2_CID_MPEG_VIDC_VIDEO_PRIORITY, v4l2Prio)) {
        mLastV4l2Priority = v4l2Prio;
    }

    const float opRate = mIntfHelper->getOperatingRate();
    if (mHasOperatingRateCtrl && opRate > 0.0f && opRate != mLastOperatingRate &&
        mV4l2.setOperatingRate(opRate)) {
        mLastOperatingRate = opRate;
    }

    const float fps = mIntfHelper->getFrameRate();
    if (fps > 0.0f && fps != mLastFrameRate && mV4l2.setFrameRate(fps)) {
        mLastFrameRate = fps;
    }

    const bool ll = mIntfHelper->getLowLatency();
    if (ll != mLastLowLatency) {
        const int32_t val = ll ? V4L2_MPEG_MSM_VIDC_ENABLE : V4L2_MPEG_MSM_VIDC_DISABLE;
        if (mV4l2.setCtrl(V4L2_CID_MPEG_VIDC_VIDEO_LOWLATENCY_MODE, val)) {
            if (mHasLowLatencyHintCtrl) {
                mV4l2.setCtrl(V4L2_CID_MPEG_VIDC_VIDEO_LOWLATENCY_HINT, val);
            }
            mLastLowLatency = ll;
        }
    }
#endif
}

bool OpenC2Decoder::initV4l2Locked() {
    if (!mV4l2.open(mDesc.kind)) {
        return false;
    }

    const bool isMainline = mV4l2.isMainlineVenus();
    // Each new VIDC session starts with its own control defaults.
    mControlsDirty = false;
    mDecodeOrderActive = false;
    mLastTimestampReorderDisable = -1;

    const uint32_t initW = std::max<uint32_t>(mDesc.minWidth, mIntfHelper->getWidth());
    const uint32_t initH = std::max<uint32_t>(mDesc.minHeight, mIntfHelper->getHeight());
    const uint32_t codecFourcc = V4l2Device::CodecTypeToV4l2PixFmt(mDesc.codecType);
    struct v4l2_format outFmt {};

    if (isMainline) {
        if (mDesc.isSecure) {
            OPENC2_ERROR("[%s] Mainline qcom-venus does not support secure sessions",
                         mDesc.c2Name.c_str());
            return false;
        }
        mHasOperatingRateCtrl = false;
        mHasLowLatencyHintCtrl = false;
        // Standard mainline Venus decoder controls (vdec_ctrls.c).
        mV4l2.setCtrl64(V4L2_CID_MPEG_VIDEO_DEC_CONCEAL_COLOR, 0x8000800010LL);
        const bool thumbMode = mIntfHelper->getThumbnailMode();
        const bool decodeOrder = thumbMode || mIntfHelper->getDecodeOrder();
        if (decodeOrder) {
            mDecodeOrderActive =
                mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_DEC_DISPLAY_DELAY_ENABLE, 1) &&
                mV4l2.setCtrl(V4L2_CID_MPEG_VIDEO_DEC_DISPLAY_DELAY, 0);
        }
        const float fps = mIntfHelper->getFrameRate();
        mLastFrameRate = mV4l2.setFrameRate(fps) ? fps : 0.0f;

        const V4l2Colorimetry vc = OpenC2ColorUtils::ToV4l2Colorimetry(mIntfHelper->getColorAspects());
        if (!mV4l2.setFmt(V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, initW, initH, codecFourcc,
                          &outFmt, &vc)) {
            return false;
        }
        if (!mV4l2.getFmt(V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, &outFmt) ||
            outFmt.fmt.pix_mp.plane_fmt[0].sizeimage == 0) {
            return false;
        }
    } else {
#ifdef OPENC2_MAINLINE
        return false;
#else
    // 1. Secure mode FIRST (no userspace buffer prefetch).
    if (mDesc.isSecure) {
        if (!mV4l2.setCtrl(V4L2_CID_MPEG_VIDC_VIDEO_SECURE, 1)) {
            OPENC2_ERROR("[%s] Failed to enable V4L2_CID_MPEG_VIDC_VIDEO_SECURE", mDesc.c2Name.c_str());
            return false;
        }
    }

    // 2. Conceal colors from system_properties.xml
    const auto& cfg = OpenC2VendorXML::Get();
    mV4l2.setCtrl(V4L2_CID_MPEG_VIDC_VIDEO_CONCEAL_COLOR_8BIT, cfg.decConcealColor8Bit());
    mV4l2.setCtrl(V4L2_CID_MPEG_VIDC_VIDEO_CONCEAL_COLOR_10BIT, cfg.decConcealColor10Bit());

    // 3. Enable default extradata category (crop, VUI, HDR, interlace).
    mV4l2.setCtrl(V4L2_CID_MPEG_VIDC_VIDEO_EXTRADATA, EXTRADATA_DEFAULT);
    if (mDesc.codecType == CodecType::HEIC || mIntfHelper->getDecHeifMode()) {
        mV4l2.setCtrl(V4L2_CID_MPEG_VIDC_VDEC_HEIF_MODE, V4L2_MPEG_MSM_VIDC_ENABLE);
    }

    // 4. Low-latency, thumbnail/sync-frame-only mode, picture order, priority, operating rate, framerate
    const HardwareCaps hwCaps = ProbeHardwareCaps(mDesc.kind, mDesc.codecType, mDesc.isSecure);
    mHasOperatingRateCtrl = hwCaps.hasOperatingRate;
    mHasLowLatencyHintCtrl = hwCaps.hasLowLatencyHint;
    const bool thumbMode = mIntfHelper->getThumbnailMode();
    const bool decodeOrder = thumbMode || mIntfHelper->getDecodeOrder();
    mLastLowLatency = mIntfHelper->getLowLatency() &&
            mV4l2.setCtrl(V4L2_CID_MPEG_VIDC_VIDEO_LOWLATENCY_MODE, V4L2_MPEG_MSM_VIDC_ENABLE);
    if (mLastLowLatency && mHasLowLatencyHintCtrl) {
        mV4l2.setCtrl(V4L2_CID_MPEG_VIDC_VIDEO_LOWLATENCY_HINT, V4L2_MPEG_MSM_VIDC_ENABLE);
    }
    mDecodeOrderActive = decodeOrder &&
            mV4l2.setCtrl(V4L2_CID_MPEG_VIDC_VIDEO_DECODE_ORDER, V4L2_MPEG_MSM_VIDC_ENABLE);
    applyTimestampReorderLocked();
    if (thumbMode) {
        mV4l2.setCtrl(V4L2_CID_MPEG_VIDC_VIDEO_SYNC_FRAME_DECODE, V4L2_MPEG_MSM_VIDC_ENABLE);
    }
    // Codec2 real-time priority: < 0 is realtime (V4L2 0), >= 0 is non-realtime (V4L2 1).
    const int32_t priority = mIntfHelper->getPriority() < 0 ? 0 : 1;
    mLastV4l2Priority = mV4l2.setCtrl(V4L2_CID_MPEG_VIDC_VIDEO_PRIORITY, priority) ? priority : -1;
    const float opRate = mIntfHelper->getOperatingRate();
    mLastOperatingRate = mHasOperatingRateCtrl && mV4l2.setOperatingRate(opRate) ? opRate : 0.0f;
    const float fps = mIntfHelper->getFrameRate();
    mLastFrameRate = mV4l2.setFrameRate(fps) ? fps : 0.0f;

    // 5. Configure compressed OUTPUT_MPLANE (input)
    // Pass V4L2_CID_MPEG_VIDC_VIDEO_BUFFER_SIZE_LIMIT when supported by msm_vidc
    // before S_FMT so kernel queue_setup sizes[0] aligns with C2StreamMaxBufferSizeInfo.
    const uint32_t reqMaxIn = mIntfHelper->getInputMaxBufSize();
    if (reqMaxIn > 0 && hwCaps.hasBufferSizeLimit) {
        mV4l2.setCtrl(V4L2_CID_MPEG_VIDC_VIDEO_BUFFER_SIZE_LIMIT, static_cast<int32_t>(reqMaxIn));
    }

    if (!mV4l2.setFmt(V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, initW, initH, codecFourcc, &outFmt)) {
        return false;
    }
    if (!mV4l2.getFmt(V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, &outFmt) ||
        outFmt.fmt.pix_mp.plane_fmt[0].sizeimage == 0) {
        return false;
    }
#endif
    }
    mInputBufSize = std::max(kMinInputBufferBytes, outFmt.fmt.pix_mp.plane_fmt[0].sizeimage);
    mIntfHelper->updateInputMaxBufSize(mInputBufSize);

    int32_t minOut = static_cast<int32_t>(kDefaultInputSlots);
    mV4l2.getCtrl(V4L2_CID_MIN_BUFFERS_FOR_OUTPUT, &minOut);
    uint32_t desiredIn = std::max<uint32_t>(kDefaultInputSlots, static_cast<uint32_t>(std::max<int32_t>(4, minOut)));

    uint32_t actualIn = 0;
    if (!mV4l2.reqBufs(V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, desiredIn, &actualIn) ||
        actualIn == 0) {
        return false;
    }
    mOutputBufCount = actualIn;
    mOutputSlots.resize(mOutputBufCount);

    // 6. Configure raw CAPTURE_MPLANE (output).
    // Mainline qcom-venus vdec_start_capture() no-ops until OUTPUT is streaming and
    // V4L2_EVENT_SOURCE_CHANGE fires, so defer CAPTURE REQBUFS/STREAMON until reconfig.
    mPendingStopCmd = false;
    mMainlineCaptureNeedsStreamOn = false;
    uint32_t initCapFmt = selectCaptureV4l2PixFmtLocked(
        MSM_VIDC_BIT_DEPTH_8, MSM_VIDC_PIC_STRUCT_PROGRESSIVE);
    if (isMainline) {
        mOutWidth = initW;
        mOutHeight = initH;
        mCropLeft = 0;
        mCropTop = 0;
        mCropWidth = initW;
        mCropHeight = initH;
        mOutV4l2Fmt = initCapFmt;
        mOutHalFormat = V4l2Device::V4l2PixFmtToHalPixFmt(initCapFmt);
        mCaptureNumPlanes = 1;
        mV4l2.setCaptureNumPlanes(1);
    } else if (!configureCapturePortLocked(initW, initH, initCapFmt)) {
        return false;
    }

    // 7. Start dedicated non-blocking V4L2 poll thread
    V4l2PollCallbacks cbs {};
    cbs.onOutputDq = [this](const V4l2DqBufEvent& e) { onV4l2OutputDq(e); };
    cbs.onCaptureDq = [this](const V4l2DqBufEvent& e) { onV4l2CaptureDq(e); };
    cbs.onPortReconfig = [this](const V4l2ReconfigEvent& e) { onV4l2PortReconfig(e); };
    cbs.onEosEvent = [this]() { onV4l2EosEvent(); };
    cbs.onFlushDone = [this](uint32_t f) { onV4l2FlushDone(f); };
    cbs.onReleaseBufferRef = [this](int fd, uint32_t off) { onV4l2ReleaseBufferRef(fd, off); };
    cbs.onReleaseUnqueuedBuf = [this](uint32_t idx, int fd, int64_t ts) {
        onV4l2ReleaseUnqueuedBuf(idx, fd, ts);
    };
    cbs.onFatalError = [this](uint32_t ev) { onV4l2FatalError(ev); };

    return mV4l2.startPollThread(std::move(cbs), mCaptureNumPlanes);
}

void OpenC2Decoder::flushBeforeStopLocked(std::unique_lock<std::mutex>& lk) {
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

void OpenC2Decoder::teardownV4l2Locked(std::unique_lock<std::mutex>&) {
    // Closing also releases kernel queue references when STREAMOFF fails.
    mV4l2.close();

    releaseCaptureSlotsLocked();
    for (auto& s : mOutputSlots) {
        s.heldC2Buf.reset();
        s.stagingInput.reset();
        s.inUseByDriver = false;
    }
    mOutputSlots.clear();

    mDeinterlaceC2d.reset();
}

bool OpenC2Decoder::handlePortReconfig() {
    std::unique_lock<std::mutex> lk(mLock);
    if (!mV4l2.isOpen() || mWorkerStop || mHwError) return false;

    mInReconfig = true;
    mReconfigPending = false;
    const V4l2ReconfigEvent re = mPendingReconfig;

    OPENC2_DEBUG("[%s] Handling port reconfig: %ux%u bitDepth=%u picStruct=%u",
          mDesc.c2Name.c_str(), re.width, re.height, re.bitDepth, re.picStruct);

    bool anyCapBusy = false;
    for (const auto& s : mCaptureSlots) {
        if (s.inUseByDriver) {
            anyCapBusy = true;
            break;
        }
    }
    if (anyCapBusy && mV4l2.isStreaming(V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE)) {
        mFlushDoneMask &= ~V4L2_CMD_FLUSH_CAPTURE;
        if (mV4l2.isMainlineVenus()) {
            (void)mV4l2.flush(V4L2_CMD_FLUSH_CAPTURE);
            for (auto& s : mCaptureSlots) {
                s.inUseByDriver = false;
            }
        } else if (mV4l2.flush(V4L2_CMD_FLUSH_CAPTURE)) {
            auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(1000);
            mFlushCv.wait_until(lk, deadline, [&] {
                return mWorkerStop || mHwError || mFlushing ||
                       ((mFlushDoneMask & V4L2_CMD_FLUSH_CAPTURE) != 0);
            });
        }
    }

    if (mWorkerStop || mHwError || mFlushing) {
        if (mFlushing && !mWorkerStop && !mHwError) {
            // Preserve pending reconfig across an interrupting flush_sm() so CAPTURE
            // still reconfigures once flush completes.
            mReconfigPending = true;
        }
        mInReconfig = false;
        mFlushCv.notify_all();
        notifyWorkerLocked();
        return !mHwError;
    }

    uint32_t newW = re.width;
    uint32_t newH = re.height;
    if (newW == 0 || newH == 0) {
        struct v4l2_format curCapFmt {};
        if (mV4l2.getFmt(V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, &curCapFmt)) {
            if (curCapFmt.fmt.pix_mp.width > 0) newW = curCapFmt.fmt.pix_mp.width;
            if (curCapFmt.fmt.pix_mp.height > 0) newH = curCapFmt.fmt.pix_mp.height;
        }
    }
    if (newW == 0) newW = mOutWidth;
    if (newH == 0) newH = mOutHeight;
    uint32_t newV4l2Fmt = selectCaptureV4l2PixFmtLocked(re.bitDepth, re.picStruct);

    bool ok = configureCapturePortLocked(newW, newH, newV4l2Fmt);
    if (ok) {
        if (re.cropWidth > 0 && re.cropHeight > 0) {
            mCropLeft = re.cropLeft;
            mCropTop = re.cropTop;
            mCropWidth = re.cropWidth;
            mCropHeight = re.cropHeight;
            mIntfHelper->updateOutputCrop(mCropLeft, mCropTop, mCropWidth, mCropHeight);
        }
        mEmitConfigOnNextFrame = true;
        mEmitColorOnNextFrame = true;
        mFetchFailedHard = false;
        OPENC2_INFO("[%s] Port reconfig complete: %ux%u crop=(%u,%u %ux%u) v4l2Fmt=%s(0x%x) halFmt=%s(0x%x) count=%u activeLimit=%u delay=%u",
              mDesc.c2Name.c_str(), mOutWidth, mOutHeight,
              mCropLeft, mCropTop, mCropWidth, mCropHeight,
              V4l2Device::V4l2PixFmtName(mOutV4l2Fmt), mOutV4l2Fmt,
              V4l2Device::HalPixFmtName(mOutHalFormat), mOutHalFormat,
              mCaptureBufCount, mCaptureActiveLimit, mIntfHelper->getOutputDelay());

    }
    mInReconfig = false;
    notifyWorkerLocked();
    return ok;
}

// --- Worker Thread ---

bool OpenC2Decoder::ensureBlockPoolLocked() {
    // Re-check C2PortBlockPoolsTuning::output because CCodecBufferChannel::start() configures
    // C2BufferQueueBlockPool after component->start() and setOutputSurface() may switch pool IDs.
    const C2BlockPool::local_id_t poolId = mIntfHelper->getOutputPoolId();
    if (mBlockPool && mRequestedPoolId == poolId) {
        return true;
    }
    if (poolId != mRequestedPoolId) {
        ++mPoolEpoch;
        mOutstandingOutputs = 0;
        mRequestedPoolId = poolId;
    }
    std::shared_ptr<C2BlockPool> newPool;
    c2_status_t st = android::GetCodec2BlockPool(poolId, shared_from_this(), &newPool);
    C2BlockPool::local_id_t resolvedId = poolId;
    if (st != C2_OK || !newPool) {
        if (poolId != C2BlockPool::BASIC_GRAPHIC && poolId != 0) {
            if (mBlockPoolId != UINT64_MAX) {
                OPENC2_WARN("[%s] Failed to switch output C2BlockPool (prev=%llu requested=%llu st=%d); clearing stale pool",
                      mDesc.c2Name.c_str(),
                      static_cast<unsigned long long>(mBlockPoolId),
                      static_cast<unsigned long long>(poolId), st);
                mCaptureStash.clear([](native_handle_t* h) {
                    OpenC2Gralloc::Get().freeImportedBuffer(h);
                });
                clearDpbStashedBlocksLocked();
                mBlockPool.reset();
                mBlockPoolId = UINT64_MAX;
                mFetchFailedHard = false;
            }
            return false;
        }
        st = android::GetCodec2BlockPool(C2BlockPool::BASIC_GRAPHIC, shared_from_this(), &newPool);
        if (st != C2_OK || !newPool) {
            return false;
        }
        resolvedId = C2BlockPool::BASIC_GRAPHIC;
    }
    if (mBlockPoolId != UINT64_MAX && mBlockPoolId != resolvedId) {
        // Pool changed (e.g. setOutputSurface): drop stashed blocks from the old surface pool.
        mCaptureStash.clear([](native_handle_t* h) {
            OpenC2Gralloc::Get().freeImportedBuffer(h);
        });
        clearDpbStashedBlocksLocked();
    }
    mPoolRetry.reset();
    mBlockPool = std::move(newPool);
    mBlockPoolId = resolvedId;
    mFetchFailedHard = false;
    OPENC2_DEBUG("[%s] Bound output C2BlockPool id=%llu (requested=%llu)",
          mDesc.c2Name.c_str(),
          static_cast<unsigned long long>(mBlockPoolId),
          static_cast<unsigned long long>(poolId));
    return true;
}

void OpenC2Decoder::workerLoop() {
    ::prctl(PR_SET_NAME, reinterpret_cast<unsigned long>("C2V4l2DecWork"), 0, 0, 0);
    OpenC2PerfController::setThreadBoost(true);

    while (true) {
        bool doReconfig = false;
        {
            std::unique_lock<std::mutex> lk(mLock);
            if (mWorkerStop || mHwError) break;
            if (mReconfigPending && !mFlushing) {
                doReconfig = true;
            } else if (!mFlushing && !mInReconfig) {
                const uint64_t epochBefore = mWake.snapshotLocked();
                if (mControlsDirty) {
                    mControlsDirty = false;
                    applyDynamicControlsLocked();
                }
                // Feed compressed inputs FIRST so CSD / seek keyframes reach Venus with 0ms delay
                // even if BufferQueue is momentarily full during UI scroll/pause/seek.
                pumpOutputLocked(lk);
                if (mHwError || mWorkerStop) break;
                const c2_status_t capSt = pumpCaptureLocked(lk);
                float fps = mIntfHelper->getOperatingRate();
                if (fps <= 0.0f) fps = mIntfHelper->getFrameRate();
                int retryMs = -1;
                if (!mEosReached && mInputEverQueued && !mAllocRetryTimedOut) {
                    constexpr int kRecoveryPollMs = 250;
                    constexpr int kIdleTimeoutMs = 1000;
                    constexpr int kDetachedTimeoutMs = 1500;
                    const bool hasWork = !mPendingWork.empty() || !mInFlightWork.empty() ||
                            mPendingEosWork || mHasPendingNonEmptyEos || mDrainNoEosActive;
                    const auto idleMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - mLastInputQueueTime).count();
                    const bool blocked = capSt == C2_BLOCKING || capSt == C2_TIMED_OUT;
                    if (capSt != C2_OK && idleMs >= (blocked ? kIdleTimeoutMs : kDetachedTimeoutMs)) {
                        // A pause marker stops new input, but the client can still
                        // return Surface slots needed by already submitted frames.
                        // That return need not trigger another C2Buffer callback.
                        const bool waitingForSurface = (blocked || mPoolRetry.isDetached()) &&
                                !mInFlightWork.empty() && mBlockPool &&
                                mBlockPool->getAllocatorId() ==
                                        android::C2PlatformAllocatorStore::BUFFERQUEUE;
                        if (waitingForSurface ||
                            (hasWork && !mInputPaused && (blocked || mPoolRetry.isDetached()))) {
                            retryMs = kRecoveryPollMs;
                        } else {
                            mPoolRetry.reset();
                            mAllocRetryTimedOut = true;
                        }
                    } else if (blocked) {
                        // Preserve the absolute deadline across unrelated input wakes.
                        retryMs = mPoolRetry.failures()
                                ? std::max(1, mPoolRetry.remainingMs(CapturePoolRetry::Clock::now()))
                                : ComputeOutputAllocRetryDelayMs(capSt, fps, mOutWidth, mOutHeight);
                    } else if (capSt != C2_OK && hasWork) {
                        retryMs = mPoolRetry.isDetached()
                                ? std::max(1, mPoolRetry.remainingMs(CapturePoolRetry::Clock::now()))
                                : 100;
                    }
                }
                mDebug.sample(*this, capSt, retryMs);
                mWake.waitLocked(lk, epochBefore, retryMs, [&]() {
                    return mWorkerStop || mHwError || mReconfigPending;
                });
            } else {
                const uint64_t epochBefore = mWake.snapshotLocked();
                mWake.waitLocked(lk, epochBefore, -1, [&]() {
                    return mWorkerStop || mHwError || (!mFlushing && !mInReconfig);
                });
            }
        }
        if (doReconfig) {
            if (!handlePortReconfig()) {
                OPENC2_ERROR("[%s] Port reconfiguration failed", mDesc.c2Name.c_str());
                std::shared_ptr<Listener> listener;
                {
                    std::lock_guard<std::mutex> lk(mLock);
                    mHwError = true;
                    listener = mListener;
                    mFlushCv.notify_all();
                }
                if (listener) {
                    listener->onError_nb(shared_from_this(), C2_CORRUPTED);
                }
                break;
            }
        }
    }
}

c2_status_t OpenC2Decoder::pumpCaptureLocked(std::unique_lock<std::mutex>& lk) {
    // Wait until the first input work arrives so CCodecBufferChannel::start() has finished
    // configuring C2PortBlockPoolsTuning::output (C2BufferQueueBlockPool) before we fetch
    // any graphic blocks — prevents pre-allocating throwaway BASIC_GRAPHIC buffers.
    if (!mInputEverQueued || !mV4l2.isOpen() || mEosReached || mReconfigPending || mInReconfig ||
        mFlushing || mWorkerStop || !mV4l2.isStreaming(V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE) ||
        !mV4l2.isStreaming(V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE)) {
        return C2_OK;
    }
    if (mAllocRetryTimedOut && mRequestedPoolId == mIntfHelper->getOutputPoolId()) {
        return C2_OK;
    }
    mAllocRetryTimedOut = false;
    if (!ensureBlockPoolLocked()) return C2_BAD_STATE;

    auto countBusySlots = [&]() -> uint32_t {
        uint32_t n = 0;
        for (const auto& s : mCaptureSlots) {
            if (s.inUseByDriver) ++n;
        }
        return n;
    };

    // CCodecBufferChannel::start() configures output.buffers.usage (CPU_READ) AFTER
    // component->start(). If CAPTURE is already linear NV12 and CPU_READ arrived before
    // queueing the first buffer, upgrade HAL allocation format to HAL_YCBCR_420_888 (0x23)
    // without touching V4L2 state (same QTI gralloc linear Venus NV12 layout, CPU-mappable).
    if (!mDesc.isSecure && mOutV4l2Fmt == V4L2_PIX_FMT_NV12 &&
        mOutHalFormat != PixFmt::HAL_YCBCR_420_888 &&
        (mIntfHelper->getOutputUsage() & C2MemoryUsage::CPU_READ) != 0 &&
        countBusySlots() == 0) {
        mOutHalFormat = PixFmt::HAL_YCBCR_420_888;
        mIntfHelper->updateOutputPixelFormat(mOutHalFormat);
        mEmitConfigOnNextFrame = true;
#ifndef OPENC2_MAINLINE
    } else if (!mDesc.isSecure &&
               ((mDesc.codecType == CodecType::MPEG2 && OpenC2VendorXML::Get().decMpeg2UbwcOnly()) ||
                (mDesc.codecType == CodecType::VP8 && OpenC2VendorXML::Get().decVp8LegacyOnly())) &&
               mOutV4l2Fmt == V4L2_PIX_FMT_NV12_UBWC && !mMpeg2UbwcToLinear &&
               (mIntfHelper->getOutputUsage() & C2MemoryUsage::CPU_READ) != 0 &&
               countBusySlots() == 0) {
        mMpeg2UbwcToLinear = true;
        mOutHalFormat = PixFmt::HAL_YCBCR_420_888;
        mIntfHelper->updateOutputPixelFormat(mOutHalFormat);
        mEmitConfigOnNextFrame = true;
#endif
    }

    uint64_t usageBits = mDesc.isSecure
                             ? (C2MemoryUsage::READ_PROTECTED |
                                android::C2AndroidMemoryUsage::HW_CODEC_WRITE)
                             : (mIntfHelper->getOutputUsage() |
                                android::C2AndroidMemoryUsage::HW_CODEC_WRITE);
    if (!mDesc.isSecure && mOutHalFormat == PixFmt::HAL_YCBCR_420_888) {
        usageBits |= C2MemoryUsage::CPU_READ;
    } else if (!mDesc.isSecure &&
               (mOutHalFormat == PixFmt::VENUS_NV12_UBWC ||
                mOutHalFormat == PixFmt::VENUS_TP10_UBWC)) {
        // QTI gralloc rejects UBWC formats combined with CPU_READ (EINVAL / C2_BAD_VALUE).
        usageBits &= ~uint64_t{C2MemoryUsage::CPU_READ};
    }
    const C2MemoryUsage usage(usageBits);

    // A Surface block remains in use across DQBUF until its C2Buffer is
    // destroyed. Count stashed blocks once, not firmware-only DPB references.
    const bool surface = mBlockPool->getAllocatorId() == android::C2PlatformAllocatorStore::BUFFERQUEUE;
    const uint32_t activeLimit = std::min<uint32_t>(
            surface ? mSurfaceBudget : mCaptureActiveLimit, mCaptureSlots.size());
    auto deficit = [&]() -> size_t {
        size_t used = countBusySlots();
        if (surface) used += mOutstandingOutputs + mDpbStashedBlocks.size();
        return used < activeLimit ? activeLimit - used : 0;
    };
    const size_t maxAttempts = deficit();
    uint32_t queued = 0;
    uint32_t dupRetries = 0;
    while (queued < maxAttempts) {
        if (mWorkerStop || mFlushing || mEosReached || mReconfigPending || mInReconfig) return C2_OK;
        if (!deficit()) return C2_OK;

        // Keep the negotiated extent for crops and stash matching.
        // Gralloc supplies the backing pitch and slice height.
        uint32_t w = mOutWidth;
        uint32_t h = mOutHeight;
        uint32_t fmt = mOutHalFormat;
        auto pool = mBlockPool;

        std::shared_ptr<C2GraphicBlock> block;
        native_handle_t* imported = nullptr;
        GraphicHandleInfo ginfo {};
        uint64_t ino = 0;

        CaptureBufferStash::Entry stashed {};
        if (mCaptureStash.popMatching(w, h, fmt, &stashed, [](native_handle_t* nh) {
                OpenC2Gralloc::Get().freeImportedBuffer(nh);
            })) {
            block = std::move(stashed.block);
            imported = stashed.importedHandle;
            if (imported && !OpenC2Gralloc::inspectPrivateHandle(imported, &ginfo)) {
                OpenC2Gralloc::Get().freeImportedBuffer(imported);
                imported = nullptr;
            }
            ino = stashed.inode;
        }

        if (!block || !imported) {
            if (imported) {
                OpenC2Gralloc::Get().freeImportedBuffer(imported);
                imported = nullptr;
            }
            block.reset();
            if (mPoolRetry.remainingMs(CapturePoolRetry::Clock::now()) > 0) {
                return mPoolRetry.isDetached() ? C2_BAD_STATE : C2_BLOCKING;
            }
            const auto generation = mPoolRetry.generation();
            const uint64_t poolEpoch = mPoolEpoch;
            const C2BlockPool::local_id_t boundPoolId = mBlockPoolId;
            lk.unlock();
            C2Fence fetchFence;
            // Use non-blocking 6-arg fetchGraphicBlock(..., &fence) so C2BufferQueueBlockPool
            // returns C2_BLOCKING immediately instead of blocking workerLoop / stop() / flush_sm().
            const c2_status_t fetchSt =
                pool->fetchGraphicBlock(w, h, fmt, usage, &block, &fetchFence);
            c2_status_t fenceSt = C2_OK;
            bool fenceWaited = false;
            if (fetchSt == C2_OK && block && !fetchFence.ready()) {
                fenceWaited = true;
                fenceSt = fetchFence.wait(kFenceWaitNs);
            }
            const c2_status_t st = (fetchSt != C2_OK) ? fetchSt : fenceSt;
            lk.lock();

            if (mWorkerStop || mFlushing || mEosReached || mReconfigPending || mInReconfig ||
                mCaptureSlots.empty()) {
                return C2_OK;
            }
            if (poolEpoch != mPoolEpoch || pool != mBlockPool ||
                mRequestedPoolId != mIntfHelper->getOutputPoolId()) {
                return C2_BLOCKING;
            }
            mDebug.fetched(fetchSt, fenceSt);
            // The firmware minimum or output ownership may change while fetching.
            if (surface && (!deficit() || activeLimit != std::min<size_t>(mSurfaceBudget, mCaptureSlots.size()))) {
                return C2_BLOCKING;
            }
            if (st != C2_OK || !block) {
                if (st == C2_DUPLICATE) {
                    if (++dupRetries > activeLimit) {
                        return C2_BLOCKING;
                    }
                    continue;  // Retry output-buffer fetch when the pool returns C2_DUPLICATE
                }
                if (st == C2_BLOCKING || st == C2_TIMED_OUT) {
                    const bool pending = !mPendingWork.empty() || !mInFlightWork.empty();
                    mPoolRetry.blocked(CapturePoolRetry::Clock::now(), generation, pending,
                                       mLastInputQueueTime);
                    return C2_BLOCKING;
                }
                mPoolRetry.detached(CapturePoolRetry::Clock::now(), generation);
                // Drop stashed blocks belonging to a detached/abandoned Surface producer.
                mCaptureStash.clear([](native_handle_t* h) {
                    OpenC2Gralloc::Get().freeImportedBuffer(h);
                });
                clearDpbStashedBlocksLocked();
                if (!mFetchFailedHard) {
                    OPENC2_WARN("[%s] Graphic output-buf allocation failed (phase=%s st=%d pool=%llu reqPool=%llu %ux%u fmt=%s(0x%x) usage=0x%llx busy=%u/%u delay=%u)",
                          mDesc.c2Name.c_str(),
                          (fetchSt != C2_OK) ? "fetch" : (fenceWaited ? "fence" : "null"),
                          st,
                          static_cast<unsigned long long>(boundPoolId),
                          static_cast<unsigned long long>(mIntfHelper->getOutputPoolId()),
                          w, h,
                          V4l2Device::HalPixFmtName(fmt), fmt,
                          static_cast<unsigned long long>(usageBits),
                          countBusySlots(), activeLimit, mIntfHelper->getOutputDelay());
                    mFetchFailedHard = true;
                }
                return (st != C2_OK) ? st : C2_CORRUPTED;
            }
            if (mPoolRetry.failures() || mPoolRetry.isDetached()) {
                mPoolRetry.reset();
            }
            mFetchFailedHard = false;

            imported = OpenC2Gralloc::Get().importGraphicHandle(block->handle(), &ginfo);
            if (!imported) {
                OPENC2_ERROR("[%s] Failed to import output graphic block", mDesc.c2Name.c_str());
                return C2_CORRUPTED;
            }
            ino = GetDmabufInode(ginfo.fd);
            if (isDpbReferencedLocked(ino)) {
                // Venus FW still holds a DPB reference to this dmabuf inode: stash the
                // recycled block until V4L2_EVENT_MSM_VIDC_RELEASE_BUFFER_REFERENCE arrives
                // and retry fetching a different buffer from BufferQueue.
                if (mDpbStashedBlocks.size() >= activeLimit || ++dupRetries > activeLimit) {
                    OpenC2Gralloc::Get().freeImportedBuffer(imported);
                    block.reset();
                    return C2_BLOCKING;
                }
                DpbStashedBlock stBlock {};
                stBlock.width = w;
                stBlock.height = h;
                stBlock.format = fmt;
                stBlock.inode = ino;
                stBlock.block = std::move(block);
                stBlock.importedHandle = imported;
                mDpbStashedBlocks.push_back(std::move(stBlock));
                continue;
            }
        }
        uint32_t chosenIdx = UINT32_MAX;
        // 1. Prefer the exact slot previously paired with this GraphicBuffer dmabuf inode
        if (ino != 0) {
            for (uint32_t i = 0; i < mCaptureSlots.size(); ++i) {
                if (!mCaptureSlots[i].inUseByDriver &&
                    mCaptureSlots[i].assignedInode == ino) {
                    chosenIdx = i;
                    break;
                }
            }
        }
        // 2. Otherwise pick an unassigned free slot
        if (chosenIdx == UINT32_MAX) {
            for (uint32_t i = 0; i < mCaptureSlots.size(); ++i) {
                if (!mCaptureSlots[i].inUseByDriver &&
                    mCaptureSlots[i].assignedInode == 0) {
                    chosenIdx = i;
                    break;
                }
            }
        }
        // 3. Fallback: pick any idle non-RBR slot
        if (chosenIdx == UINT32_MAX) {
            for (uint32_t i = 0; i < mCaptureSlots.size(); ++i) {
                if (!mCaptureSlots[i].inUseByDriver) {
                    chosenIdx = i;
                    break;
                }
            }
        }
        if (chosenIdx == UINT32_MAX) {
            CaptureBufferStash::Entry stEntry {};
            stEntry.width = w;
            stEntry.height = h;
            stEntry.format = fmt;
            stEntry.inode = ino;
            stEntry.block = std::move(block);
            stEntry.importedHandle = imported;
            mCaptureStash.push(std::move(stEntry), [](native_handle_t* nh) {
                OpenC2Gralloc::Get().freeImportedBuffer(nh);
            });
            return C2_OK;
        }

        auto& slot = mCaptureSlots[chosenIdx];
        if (mCapturePlane0Size > UINT32_MAX - kVp8CaptureGuardBytes) {
            OpenC2Gralloc::Get().freeImportedBuffer(imported);
            return C2_BAD_VALUE;
        }
        const uint32_t guardedSize = mCapturePlane0Size + kVp8CaptureGuardBytes;
        const bool needsVp8Guard =
            OpenC2VendorXML::Get().decVp8LegacyOnly() &&
            !mDesc.isSecure && !mMpeg2UbwcToLinear &&
            mDesc.codecType == CodecType::VP8 && mOutV4l2Fmt == V4L2_PIX_FMT_NV12 &&
            ginfo.size < guardedSize;
        const bool needsMainlineStaging =
            mV4l2.isMainlineVenus() && !mDesc.isSecure &&
            (ginfo.size < mCapturePlane0Size ||
             (mOutV4l2Fmt == V4L2_PIX_FMT_NV12 && ginfo.stride != 0 &&
              ginfo.stride != alignedWidth(mOutWidth, Packing::Venus)));
        const bool useStaging = mMpeg2UbwcToLinear || needsVp8Guard || needsMainlineStaging;

        // The capture queue cannot describe an offset within a graphic handle.
        // Staging buffers have their own size and start at offset zero.
        if (ginfo.offset || (!useStaging && ginfo.size < mCapturePlane0Size)) {
            OPENC2_ERROR("Invalid capture storage offset=%u size=%u required=%u",
                  ginfo.offset, ginfo.size, mCapturePlane0Size);
            OpenC2Gralloc::Get().freeImportedBuffer(imported);
            return C2_BAD_VALUE;
        }
        int qFd = ginfo.fd;
        uint32_t qSize = ginfo.size;
        if (useStaging) {
            const uint32_t reqStageSize =
                mMpeg2UbwcToLinear ? mCapturePlane0Size : guardedSize;
            const bool needCpuMap = !mMpeg2UbwcToLinear;
            if (!slot.stagingCapture.valid() || slot.stagingCapture.size < reqStageSize ||
                (needCpuMap && !slot.stagingCapture.vaddr)) {
                slot.stagingCapture.reset();
                if (!slot.stagingCapture.alloc(reqStageSize, /*cached=*/needCpuMap,
                                               /*mapCpu=*/needCpuMap)) {
                    OPENC2_ERROR("[%s] Failed to alloc staging capture buffer (%u bytes)",
                          mDesc.c2Name.c_str(), reqStageSize);
                    OpenC2Gralloc::Get().freeImportedBuffer(imported);
                    return C2_NO_MEMORY;
                }
            }
            qFd = slot.stagingCapture.dmabufFd;
            qSize = static_cast<uint32_t>(slot.stagingCapture.size);
            const uint64_t stgIno = GetDmabufInode(qFd);
            if (stgIno != 0) slot.assignedInode = stgIno;
        } else if (ino != 0) {
            slot.assignedInode = ino;
        }

        if (mCaptureNumPlanes >= 2) {
            if (!slot.extradata.valid() || slot.extradata.size < mExtradataSize) {
                slot.extradata.reset();
                while (!mExtradataPool.empty()) {
                    OpenC2Alloc cand = std::move(mExtradataPool.back());
                    mExtradataPool.pop_back();
                    if (cand.valid() && cand.size >= mExtradataSize) {
                        slot.extradata = std::move(cand);
                        break;
                    }
                }
                if (!slot.extradata.valid()) {
                    if (!mExtradataSize ||
                        !slot.extradata.alloc(mExtradataSize, /*cached=*/true, /*mapCpu=*/true)) {
                        OPENC2_ERROR("[%s] Extradata allocation failed on capture slot %u",
                              mDesc.c2Name.c_str(), chosenIdx);
                        OpenC2Gralloc::Get().freeImportedBuffer(imported);
                        return C2_NO_MEMORY;
                    }
                }
            }
        }

        if (surface) mDebug.block(*this, true, *block, chosenIdx);
        slot.poolEpoch = mPoolEpoch;
        slot.surfaceBound = pool->getAllocatorId() == android::C2PlatformAllocatorStore::BUFFERQUEUE;
        slot.block = std::move(block);
        slot.importedHandle = imported;
        slot.dmabufFd = qFd;
        slot.usesStaging = useStaging;
        slot.inUseByDriver = true;

        // Pass exact handle->size (or staging size) so smooth-streaming/scan-type changes match.
        int exFd = (mCaptureNumPlanes >= 2 && slot.extradata.valid()) ? slot.extradata.dmabufFd : -1;
        uint32_t exLen = (exFd >= 0) ? static_cast<uint32_t>(slot.extradata.size) : 0u;
        if (!mV4l2.qBufCapture(chosenIdx, qFd, qSize, exFd, exLen)) {
            OpenC2Gralloc::Get().freeImportedBuffer(slot.importedHandle);
            slot.importedHandle = nullptr;
            slot.block.reset();
            slot.dmabufFd = -1;
            slot.usesStaging = false;
            slot.inUseByDriver = false;
            recycleExtradataLocked(slot.extradata);
            return C2_CORRUPTED;
        }
        ++queued;
        mLastInputQueueTime = std::chrono::steady_clock::now();
    }
    return C2_OK;
}

void OpenC2Decoder::pumpOutputLocked(std::unique_lock<std::mutex>& lk) {
    if (mHwError || mDrainNoEosActive) return;
    if (!mV4l2.isOpen() || mReconfigPending || mInReconfig || mFlushing || mWorkerStop) return;

    while (!mPendingWork.empty() && !mReconfigPending && !mInReconfig &&
           !mFlushing && !mWorkerStop && !mHwError && !mDrainNoEosActive) {
        uint32_t freeIdx = UINT32_MAX;
        for (uint32_t i = 0; i < mOutputSlots.size(); ++i) {
            if (!mOutputSlots[i].inUseByDriver) {
                freeIdx = i;
                break;
            }
        }
        if (freeIdx == UINT32_MAX && !IsPauseSignal(*mPendingWork.front())) return;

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
            applyDynamicControlsLocked();
        }

        const bool isCsd = (work->input.flags & C2FrameData::FLAG_CODEC_CONFIG) != 0;
        const bool isEos = (work->input.flags & C2FrameData::FLAG_END_OF_STREAM) != 0;
        const bool hasBuf = !work->input.buffers.empty() && work->input.buffers.front() != nullptr;

        int dmabufFd = -1;
        uint32_t offset = 0;
        uint32_t size = 0;
        uint32_t allocSize = 0;
        std::shared_ptr<C2Buffer> heldBuf;

        if (hasBuf) {
            heldBuf = work->input.buffers.front();

            const auto& linearBlocks = heldBuf->data().linearBlocks();
            if (!linearBlocks.empty()) {
                if (!OpenC2Gralloc::extractLinearDmabuf(
                        linearBlocks.front(), &dmabufFd, &offset, &size, &allocSize)) {
                    OPENC2_ERROR("[%s] Failed to extract linear dmabuf fd", mDesc.c2Name.c_str());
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
            }
        }

        if (size == 0) {
            if (isEos) {
                const bool outStreaming = mV4l2.isStreaming(V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE);
                const bool capStreaming = mV4l2.isStreaming(V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE);
                const bool canStopHw = outStreaming &&
                                       (!mV4l2.isMainlineVenus() || capStreaming);
                mPendingEosWork = std::move(work);
                if (canStopHw && !mV4l2.sendStopCmd()) {
                    lk.unlock();
                    onV4l2FatalError(V4L2_EVENT_MSM_VIDC_SYS_ERROR);
                    lk.lock();
                    return;
                }
                if (outStreaming && mV4l2.isMainlineVenus() && !capStreaming) {
                    // Wait for initial SOURCE_CHANGE + STREAMON(CAPTURE) before DEC_CMD_STOP.
                    mPendingStopCmd = true;
                } else if (!outStreaming) {
                    auto eosW = std::move(mPendingEosWork);
                    if (eosW && mListener) {
                        if (eosW->worklets.empty()) eosW->worklets.emplace_back(new C2Worklet());
                        eosW->worklets.front()->output.ordinal = eosW->input.ordinal;
                        eosW->worklets.front()->output.flags = C2FrameData::FLAG_END_OF_STREAM;
                        eosW->workletsProcessed = 1u;
                        eosW->result = C2_OK;
                        auto listener = mListener;
                        std::list<std::unique_ptr<C2Work>> done;
                        done.push_back(std::move(eosW));
                        lk.unlock();
                        listener->onWorkDone_nb(shared_from_this(), std::move(done));
                        lk.lock();
                    }
                }
            } else {
                if (work->worklets.empty()) work->worklets.emplace_back(new C2Worklet());
                work->worklets.front()->output.ordinal = work->input.ordinal;
                work->workletsProcessed = 1u;
                work->result = IsPauseSignal(*work) ? C2_OMITTED : C2_OK;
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

        uint32_t v4l2Flags = 0;
        if (!mV4l2.isMainlineVenus()) {
            if (isCsd) v4l2Flags |= V4L2_BUF_FLAG_CODECCONFIG;
            if (isEos) v4l2Flags |= V4L2_BUF_FLAG_EOS;
            if (mDesc.codecType == CodecType::HEIC) v4l2Flags |= V4L2_BUF_FLAG_PERF_MODE;
        }

        uint64_t frameIdx = work->input.ordinal.frameIndex.peeku();
        int64_t tsUs = static_cast<int64_t>(work->input.ordinal.timestamp.peeku());

        // Non-zero monotonic 32-bit tag for matching frameIndex == 0.
        uint32_t tag1 = ++mNextTag;
        if (tag1 == 0) tag1 = ++mNextTag;

        // Pin input C2LinearBlock dmabuf inode to a fixed OutputSlot when queuing zero-copy
        // so kernel 5.4 msm_comm_compare_dma_planes() reuses its SMMU mapping on every recycle.
        const bool lengthPrefixed = mIntfHelper->getDecLengthPrefixedNal();
        const bool needsStaging = lengthPrefixed ||
            (!mDesc.isSecure && allocSize < mInputBufSize && size <= mInputBufSize);
        if (!needsStaging) {
            const uint64_t inIno = GetDmabufInode(dmabufFd);
            if (inIno != 0) {
                uint32_t pinnedIdx = UINT32_MAX;
                for (uint32_t i = 0; i < mOutputSlots.size(); ++i) {
                    if (!mOutputSlots[i].inUseByDriver && mOutputSlots[i].assignedInode == inIno) {
                        pinnedIdx = i;
                        break;
                    }
                }
                if (pinnedIdx == UINT32_MAX) {
                    for (uint32_t i = 0; i < mOutputSlots.size(); ++i) {
                        if (!mOutputSlots[i].inUseByDriver && mOutputSlots[i].assignedInode == 0) {
                            pinnedIdx = i;
                            break;
                        }
                    }
                }
                if (pinnedIdx != UINT32_MAX) {
                    freeIdx = pinnedIdx;
                }
                mOutputSlots[freeIdx].assignedInode = inIno;
            }
        }

        auto& slot = mOutputSlots[freeIdx];
        int qFd = dmabufFd;
        uint32_t qOff = offset;
        uint32_t qAlloc = allocSize;

        // Kernel 5.4 vb2 __prepare_dmabuf enforces dbuf->size >= queue_setup sizes[0] (mInputBufSize).
        // For CCodec pooled buffers & secure Widevine L1 buffers (allocSize >= mInputBufSize), queue
        // ZERO-COPY directly. For smaller non-secure C2LinearBlocks (e.g. BASIC_LINEAR 4KB/64KB),
        // stage into a per-slot mInputBufSize buffer.
        bool staged = false;
        if (needsStaging) {
            const uint32_t stageSize = std::max(mInputBufSize, size);
            if (!slot.stagingInput.valid() || slot.stagingInput.size < stageSize) {
                slot.stagingInput.alloc(stageSize, /*cached=*/true, /*mapCpu=*/true);
            }
            if (slot.stagingInput.valid() && slot.stagingInput.vaddr) {
                const auto& linearBlocks = heldBuf->data().linearBlocks();
                C2ReadView rv = linearBlocks.front().map().get();
                if (rv.error() == C2_OK && rv.data() && rv.capacity() >= size) {
                    slot.stagingInput.syncStart(/*forWrite=*/true);
                    auto* dst = static_cast<uint8_t*>(slot.stagingInput.vaddr);
                    std::memcpy(dst, rv.data(), size);
                    staged = !lengthPrefixed || ConvertLengthPrefixedNals(dst, size);
                    // Framework-supplied CSD may already be in Annex B form.
                    if (!staged && isCsd && size >= 4 && !dst[0] && !dst[1] &&
                        (dst[2] == 1 || (!dst[2] && dst[3] == 1))) {
                        staged = true;
                    }
                    slot.stagingInput.syncEnd(/*forWrite=*/true);
                    qFd = slot.stagingInput.dmabufFd;
                    qOff = 0;
                    qAlloc = static_cast<uint32_t>(slot.stagingInput.size);
                }
            }
        }

        if (needsStaging && !staged) {
            if (work->worklets.empty()) work->worklets.emplace_back(new C2Worklet());
            work->worklets.front()->output.ordinal = work->input.ordinal;
            work->workletsProcessed = 1u;
            work->result = lengthPrefixed ? C2_BAD_VALUE : C2_NO_MEMORY;
            auto listener = mListener;
            if (listener) {
                std::list<std::unique_ptr<C2Work>> done;
                done.push_back(std::move(work));
                lk.unlock();
                listener->onWorkDone_nb(shared_from_this(), std::move(done));
                lk.lock();
            }
            continue;
        }

        // Key mInFlightWork by unique monotonic tag1 so duplicate client frameIndex values
        // (e.g. CSD and frame 0 both using frameIndex == 0) never overwrite an in-flight C2Work.
        const uint64_t workKey = static_cast<uint64_t>(tag1);
        slot.heldC2Buf = std::move(heldBuf);
        slot.frameIndex = workKey;
        slot.tag = tag1;
        slot.isCodecConfig = isCsd;
        slot.isEosOnly = false;
        slot.inUseByDriver = true;

        if (isEos) {
            mHasPendingNonEmptyEos = true;
            mPendingNonEmptyEosOrdinal = work->input.ordinal;
        }

        mTagToFrameIndex[tag1] = workKey;
        mInFlightWork[workKey] = std::move(work);
        mInFlightOrder.push_back(workKey);

        // Pass exact offset and size (preserves Widevine subsample size in secure playback).
        const bool qOk = mV4l2.qBufOutput(freeIdx, qFd, qOff, size, qAlloc, tsUs, v4l2Flags, tag1);
        if (qOk) {
            bool streamOk = true;
            if (!mV4l2.isStreaming(V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE)) {
                streamOk = mV4l2.streamOn(V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE);
                if (streamOk && mMainlineCaptureNeedsStreamOn) {
                    streamOk = mV4l2.streamOn(V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE);
                    mMainlineCaptureNeedsStreamOn = false;
                }
            }
            if (!streamOk) {
                // Buffer is already queued in kernel VB2; do not release slot/dmabuf here.
                lk.unlock();
                onV4l2FatalError(V4L2_EVENT_MSM_VIDC_SYS_ERROR);
                lk.lock();
                return;
            }
            // Mainline qcom-venus drains via V4L2_DEC_CMD_STOP rather than V4L2_BUF_FLAG_EOS.
            if (isEos && mV4l2.isMainlineVenus()) {
                if (mV4l2.isStreaming(V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE)) {
                    (void)mV4l2.sendStopCmd();
                } else {
                    mPendingStopCmd = true;
                }
            }
            mDebug.input();
        } else {
            if (isEos) {
                mHasPendingNonEmptyEos = false;
            }
            mTagToFrameIndex.erase(tag1);
            std::unique_ptr<C2Work> failedWork;
            auto it = mInFlightWork.find(workKey);
            if (it != mInFlightWork.end()) {
                failedWork = std::move(it->second);
                mInFlightWork.erase(it);
            }
            auto ordIt = std::find(mInFlightOrder.begin(), mInFlightOrder.end(), workKey);
            if (ordIt != mInFlightOrder.end()) mInFlightOrder.erase(ordIt);

            slot.heldC2Buf.reset();
            slot.tag = 0;
            slot.isCodecConfig = false;
            slot.inUseByDriver = false;

            if (failedWork && mListener) {
                if (failedWork->worklets.empty()) failedWork->worklets.emplace_back(std::make_unique<C2Worklet>());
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

    if (mPendingWork.empty() && mDrainNoEosPending && !mFlushing && !mWorkerStop &&
        !mReconfigPending && !mInReconfig) {
        if (!mInFlightWork.empty() && mV4l2.isStreaming(V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE)) {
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
