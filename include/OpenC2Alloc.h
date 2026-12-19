/*
 * Copyright (C) 2026 Aman <duckyduckg65@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND.
 * See LICENSE for the full license text.
 */

#pragma once

// Manage DMA-BUF lifetime, CPU mappings and cache synchronization for codec buffers.

#include <cstddef>

#include "OpenC2Debug.h"

namespace openc2 {

// Owns a non-secure DMA-BUF and its optional CPU mapping.
struct OpenC2Alloc {
    int dmabufFd = -1;
    void* vaddr = nullptr;
    size_t size = 0;
    bool isCached = false;

    OpenC2Alloc() = default;
    ~OpenC2Alloc();

    OpenC2Alloc(const OpenC2Alloc&) = delete;
    OpenC2Alloc& operator=(const OpenC2Alloc&) = delete;
    OpenC2Alloc(OpenC2Alloc&& other) noexcept;
    OpenC2Alloc& operator=(OpenC2Alloc&& other) noexcept;

    bool alloc(size_t bytes, bool cached = true, bool mapCpu = true);
    // Bracket CPU reads/writes of imported DMA-BUFs without taking ownership.
    static bool beginRead(int fd);
    static bool endRead(int fd);
    static bool beginWrite(int fd);
    static bool endWrite(int fd);
    void syncStart(bool forWrite) const;
    void syncEnd(bool forWrite) const;
    void reset();
    bool valid() const { return dmabufFd >= 0 && size > 0; }
};

}  // namespace openc2
