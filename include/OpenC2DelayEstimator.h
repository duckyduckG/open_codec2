/*
 * Copyright (C) 2026 Aman <duckyduckg65@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND.
 * See LICENSE for the full license text.
 */

#pragma once

// Decoder delay reported to Codec2 is independent of the V4L2 slot budget.
#include <algorithm>
#include <cstdint>

namespace openc2 {

inline uint32_t InitialDecoderDelay(bool secure, bool lowLatency = false) {
    if (lowLatency) return 4;
    return secure ? 11u : 18u;
}

struct OutputDelayParams {
    uint32_t minDriverCapBufs;
    uint32_t width;
    uint32_t height;
    uint32_t rate;
    uint32_t batch = 1;
    bool trimLargeFrames = true;
    bool lowLatency = false;
    bool thumbnail = false;
};

inline uint32_t DecoderDelayRate(float fps) {
    // INT_MAX is a request for unrestricted throughput, not a frame rate.
    return fps > 0 && fps < static_cast<float>(INT32_MAX) ? static_cast<uint32_t>(fps) : 0;
}

inline uint32_t EstimateDecoderOutputDelay(const OutputDelayParams& p) {
    if (p.thumbnail || p.lowLatency) {
        return std::clamp(p.minDriverCapBufs, 4u, 24u);
    }
    const uint64_t pixels = uint64_t{p.width} * p.height;
    const uint32_t batch = std::max(1u, p.batch);
    const uint32_t boost = batch == 1 && p.rate > 60 ? (p.rate - 60) / 60 : 0;
    // High-rate single-frame streams get extra credits on both sides of the floor.
    uint64_t delay = uint64_t{std::min(p.minDriverCapBufs, 24u)} * batch + boost;
    if (pixels <= 4096ull * 2160) {
        delay = std::max<uint64_t>(10, delay);
    }
    delay = std::min<uint64_t>(24, delay + boost);
    if (p.trimLargeFrames && pixels > 4096ull * 2304 && delay >= 5) {
        delay -= 4;
    }
    return static_cast<uint32_t>(delay);
}

}  // namespace openc2
