/*
 * Copyright (C) 2026 Aman <duckyduckg65@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND.
 * See LICENSE for the full license text.
 */

// Allocate shared buffers through the DMA heap backend.

#define LOG_TAG "OpenC2DmaHeap"

#include "OpenC2DmaHeap.h"

#include <BufferAllocator/BufferAllocator.h>

namespace openc2 {

int AllocateDmaHeapBuffer(size_t bytes, bool& cached) {
    static BufferAllocator allocator;
#ifdef OPENC2_MAINLINE
    int fd = allocator.Alloc("system", bytes);
    if (fd >= 0) {
        cached = true;  // Mainline /dev/dma_heap/system requires CPU cache sync.
    } else {
        OPENC2_ERROR("Allocation from system dma_heap failed (%zu bytes): %d", bytes, fd);
    }
    return fd;
#else
    const char* heap = cached ? "qcom,system" : "system-uncached";
    int fd = allocator.Alloc(heap, bytes);
    if (fd < 0) {
        fd = allocator.Alloc("system", bytes);
        if (fd >= 0) {
            cached = true;  // The system heap requires CPU cache synchronization.
        } else {
            OPENC2_ERROR("Allocation from %s and system failed (%zu bytes): %d", heap, bytes, fd);
        }
    }
    return fd;
#endif
}

}  // namespace openc2
