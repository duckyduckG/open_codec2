/*
 * Copyright (C) 2026 Aman <duckyduckg65@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND.
 * See LICENSE for the full license text.
 */

#pragma once

// Queue compressed input and return decoded graphic blocks through Codec2.

#include <C2Component.h>
#include <cutils/native_handle.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <thread>
#include <vector>

#include "OpenC2C2d.h"
#include "OpenC2Debug.h"
#include "OpenC2Interface.h"
#include "OpenC2Alloc.h"
#include "OpenC2OutputDelay.h"
#include "OpenC2Registry.h"
#include "OpenC2V4l2.h"
#include "OpenC2WorkerWait.h"

namespace openc2 {

class OpenC2Decoder : public C2Component,
                     public std::enable_shared_from_this<OpenC2Decoder> {
public:
    OpenC2Decoder(const CodecDescriptor& desc,
                 c2_node_id_t id,
                 std::shared_ptr<OpenC2Interface> intfHelper);
    ~OpenC2Decoder() override;

    c2_status_t setListener_vb(
            const std::shared_ptr<Listener>& listener,
            c2_blocking_t mayBlock) override;
    c2_status_t queue_nb(std::list<std::unique_ptr<C2Work>>* const items) override;
    c2_status_t announce_nb(const std::vector<C2WorkOutline>& items) override;
    c2_status_t flush_sm(
            flush_mode_t mode,
            std::list<std::unique_ptr<C2Work>>* const flushedWork) override;
    c2_status_t drain_nb(drain_mode_t mode) override;
    c2_status_t start() override;
    c2_status_t stop() override;
    c2_status_t reset() override;
    c2_status_t release() override;
    std::shared_ptr<C2ComponentInterface> intf() override;

private:
    static constexpr uint32_t kMinInputBufferBytes = 4u * 1024u;
    static constexpr uint32_t kVp8CaptureGuardBytes = 4u * 1024u;
    static constexpr c2_nsecs_t kFenceWaitNs = 50'000'000;

    enum class State {
        STOPPED,
        RUNNING,
        STOPPING,
        RELEASED,
    };

    struct OutputSlot {  // V4L2 OUTPUT_MPLANE = compressed input
        bool inUseByDriver = false;
        uint64_t assignedInode = 0;  // Pins dmabuf inode to fixed V4L2 slot (SMMU cache hit)
        std::shared_ptr<C2Buffer> heldC2Buf;
        OpenC2Alloc stagingInput;  // Used only when non-secure client C2LinearBlock < mInputBufSize
        uint64_t frameIndex = 0;
        uint32_t tag = 0;
        bool isCodecConfig = false;
        bool isEosOnly = false;
    };

    struct CaptureSlot {  // V4L2 CAPTURE_MPLANE = decoded graphic output
        bool inUseByDriver = false;
        uint64_t poolEpoch = 0;
        bool surfaceBound = false;
        bool usesStaging = false; // True when stagingCapture was queued to V4L2 instead of block
        uint64_t assignedInode = 0;  // Pins dmabuf inode to fixed V4L2 slot + extradata buffer
        std::shared_ptr<C2GraphicBlock> block;
        native_handle_t* importedHandle = nullptr;
        int dmabufFd = -1;
        OpenC2Alloc stagingCapture;  // Used for VP8 +4KB guard page or MPEG-2 UBWC->C2D linear readback
        OpenC2Alloc extradata;
    };

    // Tracks Venus DPB references (keyed by QBUF fd -> inode + importedHandle so the fd
    // stays open and cannot be reused by Linux before RBR arrives, without pinning C2GraphicBlock)
    // and stashes any recycled graphic blocks returned by BufferQueue while Venus references them.
    struct DpbHeldRef {
        uint64_t inode = 0;
        uint64_t seq = 0;
        native_handle_t* importedHandle = nullptr;
    };

    struct DpbStashedBlock {
        uint32_t width = 0;
        uint32_t height = 0;
        uint32_t format = 0;
        uint64_t inode = 0;
        std::shared_ptr<C2GraphicBlock> block;
        native_handle_t* importedHandle = nullptr;
    };

    // V4L2 poll thread callbacks
    void onV4l2OutputDq(const V4l2DqBufEvent& ev);
    void onV4l2CaptureDq(const V4l2DqBufEvent& ev);
    void onV4l2PortReconfig(const V4l2ReconfigEvent& ev);
    void onV4l2EosEvent();
    void onV4l2FlushDone(uint32_t flushFlags);
    void onV4l2ReleaseBufferRef(int fd, uint32_t offset);
    void onV4l2ReleaseUnqueuedBuf(uint32_t index, int fd, int64_t tsUs);
    void onV4l2FatalError(uint32_t eventType);
    static void OnOutputBufferDestroyed(const C2Buffer* buf, void* arg);
    struct OutputRelease {
        std::weak_ptr<OpenC2Decoder> decoder;
        uint64_t epoch;
    };
    void onOutputBufferReleased(uint64_t epoch);
    void recycleExtradataLocked(OpenC2Alloc& ed);

    // Hardware lifecycle
    bool initV4l2Locked();
    void applyTimestampReorderLocked();
    void applyDynamicControlsLocked();
    bool shouldDropForRenderRateLocked(int64_t timestampUs);
    void flushBeforeStopLocked(std::unique_lock<std::mutex>& lk);
    void teardownV4l2Locked(std::unique_lock<std::mutex>& lk);
    bool configureCapturePortLocked(uint32_t reqW, uint32_t reqH, uint32_t v4l2PixFmt);
    void updateOutputDelayLocked(uint32_t minimum);
    void releaseCaptureSlotsLocked();
    bool holdDpbRefLocked(int fd, uint64_t inode, native_handle_t* importedHandle);
    bool isDpbReferencedLocked(uint64_t inode) const;
    void releaseDpbRefLocked(int fd);
    void unblockDpbStashedInodeLocked(uint64_t inode);
    void dropAllDpbRefsLocked();
    void clearDpbStashedBlocksLocked();
    uint32_t selectCaptureV4l2PixFmtLocked(uint32_t bitDepth, uint32_t picStruct) const;
    bool handlePortReconfig();

    // Worker thread (pumps capture graphic blocks & compressed inputs)
    void notifyWorkerLocked() { mWake.notifyLocked(); }
    void workerLoop();
    c2_status_t pumpCaptureLocked(std::unique_lock<std::mutex>& lk);
    void pumpOutputLocked(std::unique_lock<std::mutex>& lk);
    bool ensureBlockPoolLocked();

    friend class OpenC2Debug;
    OpenC2Debug mDebug;

    CodecDescriptor mDesc;
    std::shared_ptr<OpenC2Interface> mIntfHelper;
    std::shared_ptr<OpenC2ComponentInterface> mIntf;

    mutable std::mutex mLock;
    WorkerWakeSignal mWake;
    std::condition_variable mFlushCv;

    State mState = State::STOPPED;
    std::shared_ptr<Listener> mListener;
    std::shared_ptr<C2BlockPool> mBlockPool;
    // Pool ownership changes independently of allocation retry deadlines.
    uint64_t mPoolEpoch = 0;
    size_t mOutstandingOutputs = 0;
    uint32_t mSurfaceBudget = 0;
    C2BlockPool::local_id_t mRequestedPoolId = UINT64_MAX;
    C2BlockPool::local_id_t mBlockPoolId = UINT64_MAX;
    bool mInputEverQueued = false;

    V4l2Device mV4l2;
    OpenC2C2d mDeinterlaceC2d;
    DecodedExtradata mScratchExtradata {};

    bool mHwError = false;
    bool mFlushing = false;
    bool mEosReached = false;
    bool mPendingStopCmd = false;
    bool mMainlineCaptureNeedsStreamOn = false;
    bool mDrainNoEosPending = false;
    bool mDrainNoEosActive = false;
    bool mHasPendingNonEmptyEos = false;
    C2WorkOrdinalStruct mPendingNonEmptyEosOrdinal {};
    bool mControlsDirty = false;
    bool mDecodeOrderActive = false;
    int32_t mLastTimestampReorderDisable = -1;
    int32_t mLastV4l2Priority = -1;
    float mLastOperatingRate = 0.0f;
    float mLastFrameRate = 0.0f;
    bool mLastLowLatency = false;
    bool mHasOperatingRateCtrl = false;
    bool mHasLowLatencyHintCtrl = false;
    uint32_t mFlushDoneMask = 0;
    bool mInReconfig = false;
    bool mReconfigPending = false;
    V4l2ReconfigEvent mPendingReconfig {};
    bool mEmitConfigOnNextFrame = false;
    bool mEmitColorOnNextFrame = false;
    uint32_t mLeadingCorruptDropped = 0;
    bool mFetchFailedHard = false;
    CapturePoolRetry mPoolRetry;
    bool mAllocRetryTimedOut = false;
    bool mInputPaused = false;
    std::chrono::steady_clock::time_point mLastInputQueueTime {};

    // Negotiated output geometry / format (populated from V4L2 VIDIOC_G_FMT / REQBUFS)
    float mLastRenderRate = 0.0f;
    int64_t mLastRenderTimestampUs = -1;
    int64_t mRenderRateAnchorUs = 0;
    int64_t mLastRenderBucket = -1;
    uint32_t mClientPixFmt = PixFmt::HAL_YCBCR_420_888;
    uint32_t mOutWidth = 0;
    uint32_t mOutHeight = 0;
    uint32_t mCropLeft = 0;
    uint32_t mCropTop = 0;
    uint32_t mCropWidth = 0;
    uint32_t mCropHeight = 0;
    uint32_t mOutV4l2Fmt = 0;
    uint32_t mOutHalFormat = 0;
    bool mMpeg2UbwcToLinear = false;
    uint32_t mCapturePlane0Size = 0;
    uint32_t mCaptureNumPlanes = 1;
    uint32_t mExtradataSize = 0;
    uint32_t mInputBufSize = 0;
    uint32_t mOutputBufCount = 0;
    uint32_t mCaptureBufCount = 0;
    uint32_t mCaptureActiveLimit = 0;
    uint32_t mPeakDelayRate = 0;

    std::vector<OutputSlot> mOutputSlots;
    std::vector<CaptureSlot> mCaptureSlots;
    std::vector<OpenC2Alloc> mExtradataPool;
    CaptureBufferStash mCaptureStash;
    std::map<int, DpbHeldRef> mDpbHeldRefs;
    std::map<uint64_t, uint32_t> mDpbHeldInodeCounts;
    std::set<int> mEarlyReleasedRbrFds;
    std::list<DpbStashedBlock> mDpbStashedBlocks;
    uint64_t mDpbRefSeq = 0;

    // C2Work tracking
    uint32_t mNextTag = 0;
    std::map<uint32_t, uint64_t> mTagToFrameIndex;
    bool mHasLastHdrStatic = false;
    C2HdrStaticMetadataStruct mLastHdrStatic {};
    std::deque<std::unique_ptr<C2Work>> mPendingWork;
    std::map<uint64_t, std::unique_ptr<C2Work>> mInFlightWork;
    std::deque<uint64_t> mInFlightOrder;
    std::unique_ptr<C2Work> mPendingEosWork;

    struct CallbackGuard {
        std::mutex lock;
        OpenC2Decoder* owner = nullptr;
    };
    std::shared_ptr<CallbackGuard> mConfigGuard;

    bool mWorkerStop = false;
    std::thread mWorkerThread;
};

}  // namespace openc2
