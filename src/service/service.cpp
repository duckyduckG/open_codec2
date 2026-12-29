/*
 * Copyright (C) 2026 Aman <duckyduckg65@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND.
 * See LICENSE for the full license text.
 */

// Register the AIDL Codec2 component store and serve Binder requests.
#define LOG_TAG "vendor.qti.media.c2-service"

#include <android/binder_manager.h>
#include <android/binder_process.h>
#include <codec2/aidl/ComponentStore.h>
#include <minijail.h>

#include <csignal>
#include <cstring>
#include <string>

#include "OpenC2Store.h"
#include "OpenC2Version.h"

static constexpr const char* kBaseSeccompPolicyPath =
        "/vendor/etc/seccomp_policy/codec2.vendor.base-arm64.policy";
static constexpr const char* kExtSeccompPolicyPath =
        "/vendor/etc/seccomp_policy/codec2.vendor.ext-arm64.policy";

int main(int argc, char** argv) {
    std::signal(SIGPIPE, SIG_IGN);
    OPENC2_INFO("OpenC2 v%s AIDL HAL service starting...", OPENC2_VERSION_STRING);

    android::SetUpMinijail(kBaseSeccompPolicyPath, kExtSeccompPolicyPath);

    if (argc > 0 && argv != nullptr && argv[0] != nullptr) {
        ::strlcpy(argv[0], "media.hwcodec", std::strlen(argv[0]) + 1);
    }

    ABinderProcess_setThreadPoolMaxThreadCount(16);
    ABinderProcess_startThreadPool();

    std::shared_ptr<C2ComponentStore> c2Store = openc2::OpenC2Store::Create();
    if (!c2Store) {
        OPENC2_ERROR("Failed to create OpenC2Store");
        return 1;
    }

    using ::aidl::android::hardware::media::c2::utils::ComponentStore;
    std::shared_ptr<ComponentStore> service =
            ::ndk::SharedRefBase::make<ComponentStore>(c2Store);
    if (!service) {
        OPENC2_ERROR("Cannot create Codec2 AIDL ComponentStore wrapper");
        return 1;
    }

    const std::string instance = std::string(ComponentStore::descriptor) + "/default";
    binder_status_t status =
            AServiceManager_addService(service->asBinder().get(), instance.c_str());
    if (status != STATUS_OK) {
        OPENC2_ERROR("Cannot register %s (status=%d)", instance.c_str(), status);
        return 1;
    }

    OPENC2_INFO("Registered %s", instance.c_str());
    ABinderProcess_joinThreadPool();
    return 0;
}
