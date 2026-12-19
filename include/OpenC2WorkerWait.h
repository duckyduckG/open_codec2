/*
 * Copyright (C) 2026 Aman <duckyduckg65@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND.
 * See LICENSE for the full license text.
 */

#pragma once

// Choose the decoder worker wait interval when output buffers are unavailable.

#include <C2.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>

namespace openc2 {

// Output-buffer allocation retry backoff policy:
// - Returns -1 for idle / full queue / hard errors (e.g. C2_BAD_VALUE st=22 from a frozen app
//   or detached Surface -ENODEV) so the worker sleeps purely event-driven with zero polling.
// - Returns an adaptive retry delay in milliseconds ONLY on C2_BLOCKING / C2_TIMED_OUT:
//   * <= 4K (0x870000 pixels) and 0 < fps <= 60: 2000 / fps ms (clamped 10..66 ms).
//   * > 60 fps, > 4K, or unspecified fps (e.g. secure linear pool): 10 ms.
inline int ComputeOutputAllocRetryDelayMs(c2_status_t allocStatus,
                                          float fps,
                                          uint32_t width,
                                          uint32_t height) {
    if (allocStatus != C2_BLOCKING && allocStatus != C2_TIMED_OUT) {
        return -1;
    }
    const uint64_t pixels = static_cast<uint64_t>(width) * height;
    if (fps > 0.0f && fps <= 60.0f && pixels <= 0x870000ULL) {
        return static_cast<int>(std::clamp(2000.0f / fps, 10.0f, 66.0f));
    }
    return 10;
}

// Only throttle fresh graphic pool requests. Input work and recycled blocks can
// still progress while the consumer holds all available output buffers.
class CapturePoolRetry {
public:
    using Clock = std::chrono::steady_clock;
    using Time = Clock::time_point;

    void reset() {
        const auto next = mGeneration + 1;
        *this = {};
        mGeneration = next;
    }

    // Input notifications cannot repair an abandoned producer. Keep the
    // deadline until a release, pool change or successful fetch.
    void detached(Time now, uint64_t beforeFetch) {
        if (beforeFetch != mGeneration) return;
        reset();
        mDetached = true;
        mDeadline = now + std::chrono::milliseconds(100);
    }

    bool isDetached() const { return mDetached; }

    void inputQueued(Time now) {
        if (mDetached) return;
        // Resume immediately after an idle period. Ordinary input bursts
        // still respect a short retry deadline.
        if (mIdle) {
            ++mGeneration;
            mIdle = false;
            mDeadline = {};
            return;
        }
        mDeadline = std::min(mDeadline, now + std::chrono::milliseconds(16));
    }

    void released() {
        mDetached = false;
        ++mGeneration;
        mDeadline = {};
        mIdle = false;
        if (mFailures) ++mReleases;
    }

    uint64_t generation() const { return mGeneration; }
    uint32_t failures() const { return mFailures; }
    uint32_t releases() const { return mReleases; }

    int64_t elapsedMs(Time now) const {
        return mFailures ? std::chrono::duration_cast<std::chrono::milliseconds>(
                                   now - mFirstFailure).count() : 0;
    }

    int remainingMs(Time now) const {
        if (mDeadline <= now) return 0;
        return static_cast<int>(std::chrono::ceil<std::chrono::milliseconds>(
                mDeadline - now).count());
    }

    void blocked(Time now, uint64_t beforeFetch, bool pending, Time lastActivity) {
        // A release, reset or pool switch supersedes the whole fetch result.
        if (beforeFetch != mGeneration) return;
        mDetached = false;
        if (!mFailures) mFirstFailure = now;
        ++mFailures;
        // Pending work can remain in the decoder throughout a pause. Back
        // off only when both input and buffer release activity have stopped.
        using namespace std::chrono;
        const auto quiet = now - lastActivity;
        mIdle = quiet >= milliseconds(100) && elapsedMs(now) >= 100;
        int delay = 2 << std::min(mFailures - 1, pending ? 3u : 5u);
        if (mIdle) {
            delay = quiet >= milliseconds(250) ? 100 : 50;
        }
        mDeadline = now + std::chrono::milliseconds(delay);
    }

private:
    bool mDetached = false;
    bool mIdle = false;
    Time mDeadline {};
    Time mFirstFailure {};
    uint64_t mGeneration = 0;
    uint32_t mFailures = 0;
    uint32_t mReleases = 0;
};

// Monotonic epoch-backed condition variable for codec worker threads.
// Prevents lost wakeups when the worker unlocks its mutex around blocking allocator calls
// (fetchGraphicBlock / fetchLinearBlock), while sleeping with zero wakeups when idle.
class WorkerWakeSignal {
public:
    uint64_t snapshotLocked() const { return mEpoch; }

    void notifyLocked() {
        ++mEpoch;
        mCv.notify_all();
    }

    template <typename Pred>
    void waitLocked(std::unique_lock<std::mutex>& lk,
                    uint64_t epochBefore,
                    int retryDelayMs,
                    Pred&& extraWake) {
        auto pred = [&]() { return (mEpoch != epochBefore) || extraWake(); };
        if (pred()) return;
        if (retryDelayMs > 0) {
            mCv.wait_for(lk, std::chrono::milliseconds(retryDelayMs), pred);
        } else {
            mCv.wait(lk, pred);
        }
    }

private:
    std::condition_variable mCv;
    uint64_t mEpoch = 0;
};

}  // namespace openc2
