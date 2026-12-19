/*
 * Copyright (C) 2026 Aman <duckyduckg65@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND.
 * See LICENSE for the full license text.
 */

#pragma once

// Session-local playback tracing, property-gated domain diagnostics, and test overrides.
#include <log/log.h>

#include <chrono>
#include <cstdint>

// Keep the component LOG_TAG and Android priorities at the call site.
#define OPENC2_ERROR(...) ALOGE(__VA_ARGS__)
#define OPENC2_WARN(...) ALOGW(__VA_ARGS__)
#define OPENC2_INFO(...) ALOGI(__VA_ARGS__)
#define OPENC2_VERBOSE(...) ALOGV(__VA_ARGS__)

// Playback traces are independently gated by the session property.
#define OPENC2_TRACE(...) ALOGD(__VA_ARGS__)

#ifdef DEBUG
#define OPENC2_DEBUG(...) ALOGD(__VA_ARGS__)
#else
#define OPENC2_DEBUG(...) ((void)0)
#endif

// Property-gated domain diagnostics, disabled by default.
// Master switch: vendor.debug.openc2.all=1
// Per-domain:    vendor.debug.openc2.{flow,v4l2,enc,c2d,caps}=1
#define OPENC2_DLOG(domain, ...)                                                              \
    do {                                                                                      \
        if (__builtin_expect(openc2::DebugEnabled(openc2::DebugDomain::domain), 0)) {         \
            ALOGD(__VA_ARGS__);                                                               \
        }                                                                                     \
    } while (0)

class C2GraphicBlock;

namespace openc2 {

class OpenC2Decoder;

enum class DebugDomain : uint32_t {
    Flow = 1u << 0,
    V4l2 = 1u << 1,
    Enc  = 1u << 2,
    C2d  = 1u << 3,
    Caps = 1u << 4,
    All  = 0x1Fu,
};

// Read vendor.debug.openc2.* once at service startup.
bool DebugEnabled(DebugDomain domain);

// Optional override for Venus linear layout (-1: auto, 0: 512x512, 1: 128x32).
int LegacyVenusLayoutOverride();
void SetLegacyVenusLayoutOverride(int mode);

// Called with the decoder lock held. Keep diagnostics independent of buffer ownership.
class OpenC2Debug {
public:
    void start(bool secure);
    void sample(const OpenC2Decoder& decoder, int status, int retryMs);
    void event(const OpenC2Decoder& decoder, const char* name, int status = 0, int retryMs = -1) const;
    void block(const OpenC2Decoder& decoder, bool fetched, const C2GraphicBlock& block, uint32_t index);
    void fetched(int fetchStatus, int fenceStatus);
    void input() { if (mEnabled) ++mInputs; }
    void dequeue() { if (mEnabled) ++mDequeued; }
    void produced(uint64_t frame);
    void released() { if (mEnabled) ++mReleased; }
    void referenceReleased() { if (mEnabled) ++mRefEvents; }
    void returnedToSurface() { if (mEnabled) ++mReturned; }

private:
    struct Surface {
        uint32_t generation = 0;
        uint64_t producer = 0;
    } mFetch, mDq;
    bool mEnabled = false;
    uint32_t mInputs = 0, mDequeued = 0, mProduced = 0, mReleased = 0, mRefEvents = 0;
    uint32_t mFetchOk = 0, mFetchBlocked = 0, mFenceFailures = 0, mReturned = 0;
    uint64_t mLastFrame = 0;
    std::chrono::steady_clock::time_point mNextSample {};
};

// Lightweight periodic stats reporter gated by vendor.qc2.log.stats.delay (0 = disabled).
class OpenC2StatsReporter {
public:
    void setDelayMs(int32_t delayMs) {
        mDelayMs = delayMs > 0 ? delayMs : 0;
        if (mDelayMs == 0) mWindowStart = {};
    }
    int32_t delayMs() const { return mDelayMs; }
    void recordInput() {
        if (mDelayMs > 0) ++mInFrames;
    }
    bool recordOutput(const char* name) {
        if (mDelayMs <= 0) return false;
        ++mOutFrames;
        const auto now = std::chrono::steady_clock::now();
        if (mWindowStart == std::chrono::steady_clock::time_point{}) {
            mWindowStart = now;
            return false;
        }
        const auto elapsedMs =
            std::chrono::duration_cast<std::chrono::milliseconds>(now - mWindowStart).count();
        if (elapsedMs < mDelayMs) return false;
        const double fps = elapsedMs > 0 ? (mOutFrames * 1000.0 / elapsedMs) : 0.0;
        (void)fps;
        OPENC2_INFO("[%s] stats: in=%u out=%u window=%lldms fps=%.1f",
                    name ? name : "OpenC2", mInFrames, mOutFrames,
                    static_cast<long long>(elapsedMs), fps);
        mInFrames = 0;
        mOutFrames = 0;
        mWindowStart = now;
        return true;
    }

private:
    int32_t mDelayMs = 0;
    uint32_t mInFrames = 0;
    uint32_t mOutFrames = 0;
    std::chrono::steady_clock::time_point mWindowStart {};
};

}  // namespace openc2
