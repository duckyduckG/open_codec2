/*
 * Copyright (C) 2026 Aman <duckyduckg65@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND.
 * See LICENSE for the full license text.
 */

// Allocate shared buffers through the ION backend.

#define LOG_TAG "OpenC2Ion"

#include "OpenC2Ion.h"

#include <errno.h>
#include <ion/ion.h>
#include <linux/msm_ion.h>
#include <linux/msm_ion_ids.h>
#include <unistd.h>

#include <mutex>

namespace openc2 {

namespace {

int GetIonDeviceLocked() {
    static int sIonDev = -1;
    if (sIonDev < 0) {
        sIonDev = ::ion_open();
        if (sIonDev < 0) {
            OPENC2_ERROR("ion_open failed: %d", sIonDev);
        }
    }
    return sIonDev;
}

std::mutex& IonMutex() {
    static std::mutex sLock;
    return sLock;
}

}  // namespace

int AllocateIonBuffer(size_t bytes, size_t alignment, bool cached) {
    int device = -1;
    {
        std::lock_guard<std::mutex> lk(IonMutex());
        device = GetIonDeviceLocked();
    }
    if (device < 0) return -1;
    int fd = -1;
    const int rc = ::ion_alloc_fd(device, bytes, alignment, ION_HEAP(ION_SYSTEM_HEAP_ID),
                                  cached ? ION_FLAG_CACHED : 0u, &fd);
    if (rc != 0 || fd < 0) {
        OPENC2_ERROR("ion_alloc_fd(%zu bytes) failed: rc=%d errno=%d fd=%d", bytes, rc, errno, fd);
        if (fd >= 0) ::close(fd);
        return -1;
    }
    return fd;
}

}  // namespace openc2
