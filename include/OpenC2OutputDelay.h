/*
 * Copyright (C) 2026 Aman <duckyduckg65@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND.
 * See LICENSE for the full license text.
 */

#pragma once

#include <algorithm>
#include <cstdint>
#include <deque>
#include <memory>

#include <C2Buffer.h>
#include <cutils/native_handle.h>

namespace openc2 {

// Computes the monotonic C2PortActualDelayTuning::output value from Venus's
// V4L2_CID_MIN_BUFFERS_FOR_CAPTURE, resolution, frame rate, and session mode.
struct OutputDelayParams {
    uint32_t minDriverCapBufs = 8;
    uint32_t captureActiveLimit = 12;
    uint32_t width = 0;
    uint32_t height = 0;
    float fps = 30.0f;
    bool isLowLatency = false;
    bool isSecure = false;
    bool isThumbnail = false;
    uint32_t previousDelay = 0;
};

inline uint32_t EstimateDecoderOutputDelay(const OutputDelayParams& p) {
    if (p.isThumbnail) {
        const uint32_t thumb = std::clamp<uint32_t>(p.minDriverCapBufs, 4u, 24u);
        return std::max<uint32_t>(p.previousDelay, thumb);
    }
    const uint32_t minReported = p.isLowLatency ? 4u : (p.isSecure ? 10u : 10u);
    const uint64_t pixels = static_cast<uint64_t>(p.width) * static_cast<uint64_t>(p.height);
    const bool isHighThroughput = (pixels >= (3840ull * 2160ull)) && (p.fps >= 50.0f);
    const uint32_t extraHeadroom = p.isLowLatency ? 0u : (isHighThroughput ? 2u : 1u);
    uint32_t target = std::clamp<uint32_t>(
        std::max<uint32_t>(minReported, p.captureActiveLimit + extraHeadroom), 4u, 24u);
    if (pixels > (4096ull * 2304ull) && target > 8u) {
        // Above 4K (e.g. 8K), trim 4 buffers to avoid BufferQueue OOM.
        target -= 4u;
    }
    return std::max<uint32_t>(p.previousDelay, target);
}

// Lightweight BufferStash for decoder CAPTURE graphic blocks:
// Retains fetched-but-not-yet-queued blocks when V4L2 slots are momentarily saturated
// (avoiding redundant BufferQueue cancel/re-fetch churn), and releases mismatched entries
// immediately on geometry/format change or teardown.
class CaptureBufferStash {
public:
    struct Entry {
        uint32_t width = 0;
        uint32_t height = 0;
        uint32_t format = 0;
        uint64_t inode = 0;
        std::shared_ptr<C2GraphicBlock> block;
        native_handle_t* importedHandle = nullptr;
    };

    static constexpr size_t kMaxStashSize = 24;

    bool empty() const { return mEntries.empty(); }
    size_t size() const { return mEntries.size(); }

    template <typename FreeHandleFn>
    bool push(Entry entry, FreeHandleFn&& freeHandle) {
        if (mEntries.size() >= kMaxStashSize) {
            if (entry.importedHandle) freeHandle(entry.importedHandle);
            return false;
        }
        mEntries.push_back(std::move(entry));
        return true;
    }

    template <typename FreeHandleFn>
    bool popMatching(uint32_t width, uint32_t height, uint32_t format,
                     Entry* out, FreeHandleFn&& freeHandle) {
        while (!mEntries.empty()) {
            Entry e = std::move(mEntries.front());
            mEntries.pop_front();
            if (e.width == width && e.height == height && e.format == format && e.block) {
                if (out) *out = std::move(e);
                return true;
            }
            if (e.importedHandle) freeHandle(e.importedHandle);
        }
        return false;
    }

    template <typename FreeHandleFn>
    void clear(FreeHandleFn&& freeHandle) {
        for (auto& e : mEntries) {
            if (e.importedHandle) {
                freeHandle(e.importedHandle);
                e.importedHandle = nullptr;
            }
            e.block.reset();
        }
        mEntries.clear();
    }

private:
    std::deque<Entry> mEntries;
};

}  // namespace openc2
