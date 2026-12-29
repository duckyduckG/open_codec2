/*
 * Copyright (C) 2026 Aman <duckyduckg65@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND.
 * See LICENSE for the full license text.
 */

#pragma once

// Prepare graphic input, configure Venus and return compressed Codec2 output.

#include <C2Component.h>
#include <cutils/native_handle.h>

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <list>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "OpenC2Debug.h"
#include "OpenC2C2d.h"
#include "OpenC2Gralloc.h"
#include "OpenC2Interface.h"
#include "OpenC2Alloc.h"
#include "OpenC2Registry.h"
#include "OpenC2V4l2.h"
#include "OpenC2WorkerWait.h"

namespace openc2 {

// Supports non-secure & secure zero-copy encoding, RGBA_8888 ScreenRecorder + VPE CSC,
// HDR10 static metadata, rotation, input crop, temporal layering, B-frames, QP range,
// intra-refresh (cyclic & random), and libqdMetaData gralloc color/VT timestamp reading.
class OpenC2Encoder : public C2Component,
                     public std::enable_shared_from_this<OpenC2Encoder> {
public:
    OpenC2Encoder(const CodecDescriptor& desc,
                 c2_node_id_t id,
                 std::shared_ptr<OpenC2Interface> intfHelper);
    ~OpenC2Encoder() override;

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
    static constexpr uint32_t kOutputBlockAlignment = 64u * 1024u;
    static constexpr uint32_t kOutputBlockMask = kOutputBlockAlignment - 1u;
    static constexpr int kOutputFetchAttempts = 3;
    static constexpr uint32_t kOutputRetryDelayUs = 5000;
    static constexpr c2_nsecs_t kFenceWaitNs = 50'000'000;

    enum class State {
        STOPPED,
        RUNNING,
        STOPPING,
        RELEASED,
    };

    struct OutputSlot {  // V4L2 OUTPUT_MPLANE = raw graphic input
        bool inUseByDriver = false;
        uint64_t assignedInode = 0;  // Pins Camera GraphicBuffer inode to fixed V4L2 slot (SMMU cache hit)
        std::shared_ptr<C2Buffer> heldC2Buf;
        native_handle_t* importedHandle = nullptr;
        OpenC2Alloc c2dYuv;          // Populated only when C2D converts RGBA_8888 -> NV12_UBWC/NV12
        OpenC2Alloc mirrored;  // Lazy CPU fallback when VIDC cannot flip a linear frame.
        OpenC2Alloc inputExtradata;  // Populated when ROI / CVP 2-plane input extradata is enabled
        uint64_t frameIndex = 0;
        int64_t timestampUs = 0;
    };

    struct CaptureSlot {  // V4L2 CAPTURE_MPLANE = compressed bitstream output
        bool inUseByDriver = false;
        OpenC2Alloc bitstream;                         // Non-secure path (CPU-mapped DMA-BUF)
        std::shared_ptr<C2LinearBlock> secureBlock;  // Secure path (zero-copy CP_BITSTREAM)
        int dmabufFd = -1;
        uint32_t allocSize = 0;
    };

    void onV4l2OutputDq(const V4l2DqBufEvent& ev);
    void onV4l2CaptureDq(const V4l2DqBufEvent& ev);
    void onV4l2FlushDone(uint32_t flushFlags);
    void onV4l2FatalError(uint32_t eventType);

    bool initV4l2Locked();
    void flushBeforeStopLocked(std::unique_lock<std::mutex>& lk);
    bool ensureInputPortConfiguredLocked(const GraphicHandleInfo& ginfo);
    void applyDynamicConfigsLocked();
    void applyMirrorLocked();
    void applyColorAspectsLocked(const C2ColorAspectsStruct& ca);
    void teardownV4l2Locked(std::unique_lock<std::mutex>& lk);
    bool queueAllNonSecureCaptureSlotsLocked();
    c2_status_t pumpSecureCaptureSlotsLocked(std::unique_lock<std::mutex>& lk);

    void notifyWorkerLocked() { mWake.notifyLocked(); }
    void workerLoop();
    void pumpOutputLocked(std::unique_lock<std::mutex>& lk);
    bool ensureBlockPoolLocked();

    CodecDescriptor mDesc;
    std::shared_ptr<OpenC2Interface> mIntfHelper;
    std::shared_ptr<OpenC2ComponentInterface> mIntf;

    mutable std::mutex mLock;
    WorkerWakeSignal mWake;
    std::condition_variable mFlushCv;

    State mState = State::STOPPED;
    std::shared_ptr<Listener> mListener;
    std::shared_ptr<C2BlockPool> mBlockPool;
    C2BlockPool::local_id_t mBlockPoolId = UINT64_MAX;

    V4l2Device mV4l2;

    bool mHwError = false;
    bool mFlushing = false;
    uint64_t mFlushEpoch = 0;
    bool mDrainNoEosPending = false;
    bool mDrainNoEosActive = false;
    bool mHasPendingNonEmptyEos = false;
    C2WorkOrdinalStruct mPendingNonEmptyEosOrdinal {};
    uint32_t mFlushDoneMask = 0;
    bool mInputConfigured = false;
    bool mUsesC2d = false;
    bool mUsesYv12 = false;
    bool mUsesYuvRepack = false;
    OpenC2C2d mC2d;
    uint32_t mMinBitrate = 1;
    uint32_t mMaxBitrate = UINT32_MAX;
    bool mCaptureStreamingStarted = false;
    bool mAppliedGrallocColor = false;
    C2ColorAspectsStruct mEffectiveColorAspects {};
    uint32_t mLastBitrate = 0;
    int32_t mLastComplexity = -1;
    uint32_t mSoftwareMirror = 0;
    uint32_t mInputSizeImage = 0;
    int32_t mLastHFlip = -1;
    int32_t mLastVFlip = -1;
    int32_t mLastExternalBlur = -1;
    int32_t mLastCvpSkipRatio = -1;
    bool mEncRoiEnabled = false;
    bool mEncCvpEnabled = false;
    uint32_t mVp8LtrCount = 0;
    bool mUsesConstantQuality = false;
    float mLastFrameRate = 0.0f;
    float mLastOperatingRate = -1.0f;  // Negative when the control is absent.
    uint32_t mLastV4l2InFmt = 0;
    uint32_t mOutputBufCount = 0;
    uint32_t mCaptureBufCount = 0;
    uint32_t mCaptureBufSize = 0;
    uint32_t mHeicTilesPerFrame = 1;
    uint32_t mHeicTilesEmitted = 0;

    std::vector<OutputSlot> mOutputSlots;
    std::vector<CaptureSlot> mCaptureSlots;

    std::deque<std::unique_ptr<C2Work>> mPendingWork;
    std::deque<std::unique_ptr<C2Work>> mInFlightWork;
    std::vector<uint8_t> mPendingCsd;
    bool mSentCsd = false;

    bool mWorkerStop = false;
    std::thread mWorkerThread;
};

}  // namespace openc2
