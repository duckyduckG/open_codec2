/*
 * Copyright (C) 2026 Aman <duckyduckg65@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND.
 * See LICENSE for the full license text.
 */

#define LOG_TAG "OpenC2DmaHeap"

#include "OpenC2DmaHeap.h"

#include <BufferAllocator/BufferAllocator.h>
#include <log/log.h>

namespace openc2 {

int AllocateDmaHeapBuffer(size_t bytes, bool& cached) {
    static BufferAllocator allocator;
    const char* heap = cached ? "qcom,system" : "system-uncached";
    int fd = allocator.Alloc(heap, bytes);
    if (fd < 0) {
        fd = allocator.Alloc("system", bytes);
        if (fd >= 0) {
            cached = true;  // The system heap requires CPU cache synchronization.
        } else {
            ALOGE("Allocation from %s and system failed (%zu bytes): %d", heap, bytes, fd);
        }
    }
    return fd;
}

}  // namespace openc2
