/*
 * Copyright (C) 2026 Aman <duckyduckg65@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND.
 * See LICENSE for the full license text.
 */

// Allocate a codec buffer and manage its CPU mapping and file descriptor.

#define LOG_TAG "OpenC2Alloc"

#include "OpenC2Alloc.h"

#ifdef OPENC2_USE_DMA_HEAP
#include "OpenC2DmaHeap.h"
#else
#include "OpenC2Ion.h"
#endif
#include <linux/dma-buf.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <cstdint>
#include <limits>
#include <utility>

namespace openc2 {

namespace {
static constexpr size_t kAlignment = 4096;

static bool DoDmaBufSync(int fd, uint64_t flags) {
    struct dma_buf_sync sync {};
    sync.flags = flags;
    int rc;
    do {
        rc = ::ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync);
    } while (rc < 0 && errno == EINTR);
    return rc == 0;
}
}  // namespace

OpenC2Alloc::~OpenC2Alloc() {
    reset();
}

OpenC2Alloc::OpenC2Alloc(OpenC2Alloc&& other) noexcept {
    *this = std::move(other);
}

OpenC2Alloc& OpenC2Alloc::operator=(OpenC2Alloc&& other) noexcept {
    if (this != &other) {
        reset();
        dmabufFd = std::exchange(other.dmabufFd, -1);
        vaddr = std::exchange(other.vaddr, nullptr);
        size = std::exchange(other.size, 0);
        isCached = std::exchange(other.isCached, false);
    }
    return *this;
}

bool OpenC2Alloc::alloc(size_t bytes, bool cached, bool mapCpu) {
    reset();
    if (bytes == 0 || bytes > std::numeric_limits<size_t>::max() - (kAlignment - 1)) {
        return false;
    }
    const size_t aligned = (bytes + kAlignment - 1) & ~(kAlignment - 1);

#ifdef OPENC2_USE_DMA_HEAP
    dmabufFd = AllocateDmaHeapBuffer(aligned, cached);
#else
    dmabufFd = AllocateIonBuffer(aligned, kAlignment, cached);
#endif
    if (dmabufFd < 0) return false;

    size = aligned;
    isCached = cached;
    if (mapCpu) {
        void* p = ::mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, dmabufFd, 0);
        if (p == MAP_FAILED) {
            OPENC2_ERROR("mmap(fd=%d, len=%zu) failed: %s", dmabufFd, size, std::strerror(errno));
            reset();
            return false;
        }
        vaddr = p;
    }
    return true;
}

bool OpenC2Alloc::beginRead(int fd) {
    return DoDmaBufSync(fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ);
}

bool OpenC2Alloc::endRead(int fd) {
    return DoDmaBufSync(fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ);
}

bool OpenC2Alloc::beginWrite(int fd) {
    return DoDmaBufSync(fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE);
}

bool OpenC2Alloc::endWrite(int fd) {
    return DoDmaBufSync(fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE);
}

void OpenC2Alloc::syncStart(bool forWrite) const {
    if (!isCached || dmabufFd < 0) return;
    DoDmaBufSync(dmabufFd, DMA_BUF_SYNC_START | (forWrite ? DMA_BUF_SYNC_WRITE : DMA_BUF_SYNC_READ));
}

void OpenC2Alloc::syncEnd(bool forWrite) const {
    if (!isCached || dmabufFd < 0) return;
    DoDmaBufSync(dmabufFd, DMA_BUF_SYNC_END | (forWrite ? DMA_BUF_SYNC_WRITE : DMA_BUF_SYNC_READ));
}

void OpenC2Alloc::reset() {
    if (vaddr && size > 0) {
        ::munmap(vaddr, size);
        vaddr = nullptr;
    }
    if (dmabufFd >= 0) {
        ::close(dmabufFd);
        dmabufFd = -1;
    }
    size = 0;
    isCached = false;
}

}  // namespace openc2
