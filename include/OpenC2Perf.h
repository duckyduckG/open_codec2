/*
 * Copyright (C) 2026 Aman <duckyduckg65@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND.
 * See LICENSE for the full license text.
 */

#pragma once

// Optional PerfLock and PowerHint controller loaded via ro.vendor.extension_library.

#include <cstdint>
#include <mutex>
#include <string>

namespace openc2 {

// Dynamically loads Qualcomm perf extension symbols (perf_lock_acq, perf_lock_rel,
// perf_hint) without a build-time dependency. Fail-open no-op when unavailable.
class OpenC2PerfController {
public:
    explicit OpenC2PerfController(std::string tag = "OpenC2Perf");
    ~OpenC2PerfController();

    OpenC2PerfController(const OpenC2PerfController&) = delete;
    OpenC2PerfController& operator=(const OpenC2PerfController&) = delete;

    // Acquire a perf lock with vendor opcodes; returns true if a handle was acquired.
    bool acquire(int32_t durationMs, const int32_t* opcodes, int32_t count);

    // Send a vendor power hint (e.g., video encode/decode boost).
    bool powerHint(int32_t hintId, const char* userDataStr = nullptr,
                   int32_t userData1 = 0, int32_t userData2 = -1);

    // Release any currently held perf lock handle.
    void release();

    // OSS thread-priority boost (uses POSIX setpriority; zero vendor blob dependency).
    // boost=true raises current thread priority (nice=-8); boost=false restores nice=0.
    static bool setThreadBoost(bool boost);

    bool isAvailable() const;
    bool isHeld() const;

private:
    std::string mTag;
    mutable std::mutex mLock;
    int32_t mHandle = 0;
};

}  // namespace openc2
