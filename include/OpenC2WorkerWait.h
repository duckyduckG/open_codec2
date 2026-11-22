/*
 * Copyright (C) 2026 Aman <duckyduckg65@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND.
 * See LICENSE for the full license text.
 */

#pragma once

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
