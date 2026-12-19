/*
 * Copyright (C) 2026 Aman <duckyduckg65@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND.
 * See LICENSE for the full license text.
 */

// Optional PerfLock and PowerHint wrapper using ro.vendor.extension_library.

#define LOG_TAG "OpenC2Perf"

#include "OpenC2Perf.h"

#include <dlfcn.h>
#include <sys/resource.h>
#include <sys/system_properties.h>

#include "OpenC2Debug.h"

namespace openc2 {

namespace {

struct PerfLibApi {
    using AcqFn = int (*)(int, int, int*, int);
    using RelFn = int (*)(int);
    using HintFn = int (*)(int, const char*, int, int);

    void* lib = nullptr;
    AcqFn acq = nullptr;
    RelFn rel = nullptr;
    HintFn hint = nullptr;

    PerfLibApi() {
        char path[PROP_VALUE_MAX] {};
        if (__system_property_get("ro.vendor.extension_library", path) <= 0 || !path[0]) {
            return;
        }
        lib = ::dlopen(path, RTLD_NOW | RTLD_LOCAL);
        if (!lib) {
            OPENC2_DLOG(Caps, "Perf library %s unavailable: %s", path, ::dlerror());
            return;
        }
        acq = reinterpret_cast<AcqFn>(::dlsym(lib, "perf_lock_acq"));
        rel = reinterpret_cast<RelFn>(::dlsym(lib, "perf_lock_rel"));
        hint = reinterpret_cast<HintFn>(::dlsym(lib, "perf_hint"));
        if (!acq || !rel) {
            OPENC2_DLOG(Caps, "Perf library %s missing perf_lock_acq/rel", path);
            acq = nullptr;
            rel = nullptr;
        }
    }

    ~PerfLibApi() {
        if (lib) {
            ::dlclose(lib);
            lib = nullptr;
        }
    }
};

const PerfLibApi& perfApi() {
    static const PerfLibApi api;
    return api;
}

}  // namespace

OpenC2PerfController::OpenC2PerfController(std::string tag) : mTag(std::move(tag)) {}

OpenC2PerfController::~OpenC2PerfController() {
    release();
}

bool OpenC2PerfController::isAvailable() const {
    const auto& api = perfApi();
    return (api.acq != nullptr && api.rel != nullptr) || api.hint != nullptr;
}

bool OpenC2PerfController::isHeld() const {
    std::lock_guard<std::mutex> lk(mLock);
    return mHandle > 0;
}

bool OpenC2PerfController::acquire(int32_t durationMs, const int32_t* opcodes, int32_t count) {
    if (!opcodes || count <= 0) return false;
    const auto& api = perfApi();
    if (!api.acq || !api.rel) return false;

    std::lock_guard<std::mutex> lk(mLock);
    const int handle = api.acq(mHandle, durationMs, const_cast<int32_t*>(opcodes), count);
    if (handle <= 0) {
        OPENC2_DLOG(Flow, "[%s] perf_lock_acq failed (rc=%d)", mTag.c_str(), handle);
        return false;
    }
    mHandle = handle;
    return true;
}

bool OpenC2PerfController::powerHint(int32_t hintId, const char* userDataStr,
                                     int32_t userData1, int32_t userData2) {
    const auto& api = perfApi();
    if (!api.hint) return false;
    const int rc = api.hint(hintId, userDataStr, userData1, userData2);
    return rc >= 0;
}

void OpenC2PerfController::release() {
    std::lock_guard<std::mutex> lk(mLock);
    if (mHandle <= 0) {
        mHandle = 0;
        return;
    }
    const auto& api = perfApi();
    if (api.rel) {
        const int rc = api.rel(mHandle);
        if (rc != 0) {
            OPENC2_DLOG(Flow, "[%s] perf_lock_rel(%d) returned %d", mTag.c_str(), mHandle, rc);
        }
    }
    mHandle = 0;
}

bool OpenC2PerfController::setThreadBoost(bool boost) {
    const int targetNice = boost ? -8 : 0;
    return ::setpriority(PRIO_PROCESS, 0, targetNice) == 0;
}

}  // namespace openc2
