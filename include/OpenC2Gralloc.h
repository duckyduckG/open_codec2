/*
 * Copyright (C) 2026 Aman <duckyduckg65@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND.
 * See LICENSE for the full license text.
 */

#pragma once

// Import graphic handles and expose their storage, layout and protection flags.

#include <C2Buffer.h>
#include <cutils/native_handle.h>
#include <cstdint>
#include <mutex>

#include "OpenC2Debug.h"

namespace openc2 {

struct GraphicHandleInfo {
    int fd = -1;
    int metaFd = -1;
    uint32_t size = 0;
    uint32_t offset = 0;
    int32_t format = 0;
    int32_t flags = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t stride = 0;
    bool isUbwc = false;
    bool isSecure = false;
};

// Direct IMapper@3.0 + Qualcomm private_handle_t helpers.
class OpenC2Gralloc {
public:
    static OpenC2Gralloc& Get();

    // Unwrap a C2GraphicBlock handle and import it via IMapper@3.0 so private_handle_t
    // fields (fd, fd_metadata, size, format, flags, width, height) are valid in this process.
    // Caller must free with freeImportedBuffer().
    native_handle_t* importGraphicHandle(const C2Handle* c2Handle, GraphicHandleInfo* outInfo = nullptr);
    void freeImportedBuffer(native_handle_t* importedHandle);

    // Inspect an already-imported Qualcomm private_handle_t.
    static bool inspectPrivateHandle(const native_handle_t* importedHandle, GraphicHandleInfo* outInfo);

    // Extract raw dmabuf fd, offset, payload size, and underlying alloc size from C2ConstLinearBlock.
    static bool extractLinearDmabuf(const C2ConstLinearBlock& block,
                                    int* outFd,
                                    uint32_t* outOffset,
                                    uint32_t* outSize,
                                    uint32_t* outAllocSize);

private:
    OpenC2Gralloc();
    ~OpenC2Gralloc();

    std::mutex mLock;
    void* mMapperImpl = nullptr;
};

}  // namespace openc2
