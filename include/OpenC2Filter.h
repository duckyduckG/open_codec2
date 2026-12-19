/*
 * Copyright (C) 2026 Aman <duckyduckg65@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND.
 * See LICENSE for the full license text.
 */

#pragma once

// Optional post-processing filter plugin hook (VPP / FRC / Super-Resolution).

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>

namespace openc2 {

struct FilterFrame {
    int dmabufFd = -1;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t halFormat = 0;
    uint32_t stride = 0;
    uint32_t size = 0;
    int64_t timestampUs = 0;
    bool isInterlaced = false;
};

// Abstract post-processing stage that optional vendor plugins can register.
class OpenC2FrameFilter {
public:
    virtual ~OpenC2FrameFilter() = default;
    virtual const char* name() const = 0;
    virtual bool configure(uint32_t width, uint32_t height, uint32_t halFormat, float fps) = 0;
    virtual bool process(const FilterFrame& input, FilterFrame* output) = 0;
    virtual void flush() = 0;
    virtual void reset() = 0;
};

// Thread-safe factory registry for optional post-processing filter plugins.
class OpenC2FilterRegistry {
public:
    using Factory = std::function<std::unique_ptr<OpenC2FrameFilter>()>;

    static OpenC2FilterRegistry& Get() {
        static OpenC2FilterRegistry inst;
        return inst;
    }

    void registerFilter(const std::string& filterName, Factory factory) {
        std::lock_guard<std::mutex> lk(mLock);
        if (factory) {
            mFactories[filterName] = std::move(factory);
        } else {
            mFactories.erase(filterName);
        }
    }

    std::unique_ptr<OpenC2FrameFilter> create(const std::string& filterName) const {
        std::lock_guard<std::mutex> lk(mLock);
        auto it = mFactories.find(filterName);
        return (it != mFactories.end() && it->second) ? it->second() : nullptr;
    }

    bool hasFilter(const std::string& filterName) const {
        std::lock_guard<std::mutex> lk(mLock);
        return mFactories.find(filterName) != mFactories.end();
    }

private:
    mutable std::mutex mLock;
    std::unordered_map<std::string, Factory> mFactories;
};

}  // namespace openc2
