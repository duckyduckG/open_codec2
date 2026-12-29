/*
 * Copyright (C) 2026 Aman <duckyduckg65@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND.
 * See LICENSE for the full license text.
 */

// Register the HIDL Codec2 component store and serve Binder requests.
#define LOG_TAG "vendor.qti.media.c2@1.0-service"

#include <android/hardware/media/c2/1.0/IComponentStore.h>
#include <codec2/hidl/1.0/ComponentStore.h>
#include <hidl/HidlTransportSupport.h>
#include <minijail.h>

#include <csignal>
#include <cstring>
#include <memory>

#include "OpenC2Store.h"
#include "OpenC2Version.h"

static constexpr const char* kBaseSeccompPolicyPath =
        "/vendor/etc/seccomp_policy/codec2.vendor.base-arm64.policy";
static constexpr const char* kExtSeccompPolicyPath =
        "/vendor/etc/seccomp_policy/codec2.vendor.ext-arm64.policy";

int main(int argc, char** argv) {
    std::signal(SIGPIPE, SIG_IGN);
    OPENC2_INFO("OpenC2 v%s HIDL 1.0 HAL service starting...", OPENC2_VERSION_STRING);

    android::SetUpMinijail(kBaseSeccompPolicyPath, kExtSeccompPolicyPath);

    if (argc > 0 && argv != nullptr && argv[0] != nullptr) {
        ::strlcpy(argv[0], "media.hwcodec", std::strlen(argv[0]) + 1);
    }

    android::hardware::configureRpcThreadpool(16, true /* callerWillJoin */);

    std::shared_ptr<C2ComponentStore> c2Store = openc2::OpenC2Store::Create();
    if (!c2Store) {
        OPENC2_ERROR("Failed to create OpenC2Store");
        return 1;
    }

    using ::android::hardware::media::c2::V1_0::IComponentStore;
    using ::android::hardware::media::c2::V1_0::utils::ComponentStore;
    android::sp<IComponentStore> service = new ComponentStore(c2Store);
    if (!service) {
        OPENC2_ERROR("Cannot create Codec2 HIDL 1.0 ComponentStore wrapper");
        return 1;
    }

    constexpr const char* kInstanceName = "default";
    if (service->registerAsService(kInstanceName) != android::OK) {
        OPENC2_ERROR("Cannot register android.hardware.media.c2@1.0::IComponentStore/%s", kInstanceName);
        return 1;
    }

    OPENC2_INFO("Registered android.hardware.media.c2@1.0::IComponentStore/%s", kInstanceName);
    android::hardware::joinRpcThreadpool();
    return 0;
}
