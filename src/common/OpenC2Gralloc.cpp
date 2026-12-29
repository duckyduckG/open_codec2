/*
 * Copyright (C) 2026 Aman <duckyduckg65@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND.
 * See LICENSE for the full license text.
 */

// Import graphics handles and read their backing storage and layout.

#define LOG_TAG "OpenC2Gralloc"

#include "OpenC2Gralloc.h"

#include <C2AllocatorGralloc.h>
#ifdef OPENC2_MAPPER_4
#include <android/hardware/graphics/mapper/4.0/IMapper.h>
#else
#include <android/hardware/graphics/mapper/3.0/IMapper.h>
#endif
#include <gr_priv_handle.h>
#include <sys/stat.h>

#include <limits>

namespace openc2 {

namespace {
#ifdef OPENC2_MAPPER_4
namespace MapperNs = android::hardware::graphics::mapper::V4_0;
static constexpr const char* kMapperTag = "IMapper@4.0";
#else
namespace MapperNs = android::hardware::graphics::mapper::V3_0;
static constexpr const char* kMapperTag = "IMapper@3.0";
#endif

struct MapperHolder {
    android::sp<MapperNs::IMapper> mapper;
};
}  // namespace

OpenC2Gralloc& OpenC2Gralloc::Get() {
    static OpenC2Gralloc sInstance;
    return sInstance;
}

OpenC2Gralloc::OpenC2Gralloc() {
    auto* holder = new MapperHolder();
    holder->mapper = MapperNs::IMapper::getService();
    if (holder->mapper == nullptr) {
        OPENC2_ERROR("Failed to get %s service", kMapperTag);
    }
    mMapperImpl = holder;
}

OpenC2Gralloc::~OpenC2Gralloc() {
    delete static_cast<MapperHolder*>(mMapperImpl);
    mMapperImpl = nullptr;
}

bool OpenC2Gralloc::inspectPrivateHandle(const native_handle_t* importedHandle,
                                        GraphicHandleInfo* outInfo) {
    // Some vendor mappers append private fields to the shared Qualcomm layout.
    if (!outInfo || !importedHandle || importedHandle->version != sizeof(native_handle_t) ||
        importedHandle->numFds != private_handle_t::kNumFds ||
        importedHandle->numInts < private_handle_t::NumInts()) {
        return false;
    }
    const auto* h = reinterpret_cast<const private_handle_t*>(importedHandle);
    if (h->magic != private_handle_t::kMagic || h->fd < 0) return false;

    outInfo->fd = h->fd;
    outInfo->metaFd = h->fd_metadata;
    outInfo->size = h->size;
    outInfo->offset = h->offset;
    outInfo->format = h->format;
    outInfo->flags = h->flags;
    outInfo->width = static_cast<uint32_t>(h->width > 0 ? h->width : 0);
    outInfo->height = static_cast<uint32_t>(h->height > 0 ? h->height : 0);
    outInfo->isUbwc = (h->flags & (private_handle_t::PRIV_FLAGS_UBWC_ALIGNED |
                                   private_handle_t::PRIV_FLAGS_UBWC_ALIGNED_PI)) != 0;
    outInfo->isSecure = (h->flags & private_handle_t::PRIV_FLAGS_SECURE_BUFFER) != 0;

    if (outInfo->size == 0) {
        struct stat st {};
        if (::fstat(h->fd, &st) == 0 && st.st_size > 0 && st.st_size <= UINT32_MAX) {
            outInfo->size = static_cast<uint32_t>(st.st_size);
        }
    }
    return outInfo->offset < outInfo->size;
}

native_handle_t* OpenC2Gralloc::importGraphicHandle(const C2Handle* c2Handle,
                                                   GraphicHandleInfo* outInfo) {
    if (!c2Handle) {
        return nullptr;
    }
    native_handle_t* unwrapped = android::UnwrapNativeCodec2GrallocHandle(c2Handle);
    if (!unwrapped) {
        OPENC2_ERROR("UnwrapNativeCodec2GrallocHandle failed");
        return nullptr;
    }

    auto* holder = static_cast<MapperHolder*>(mMapperImpl);
    if (!holder || holder->mapper == nullptr) {
        native_handle_delete(unwrapped);
        return nullptr;
    }

    void* imported = nullptr;
    android::hardware::hidl_handle hidlHandle(unwrapped);
    auto ret = holder->mapper->importBuffer(
        hidlHandle,
        [&](MapperNs::Error err, void* buf) {
            if (err == MapperNs::Error::NONE) {
                imported = buf;
            } else {
                OPENC2_ERROR("IMapper::importBuffer error=%d", static_cast<int>(err));
            }
        });
    native_handle_delete(unwrapped);

    if (!ret.isOk() || !imported) {
        OPENC2_ERROR("IMapper::importBuffer transaction failed");
        return nullptr;
    }

    auto* nh = static_cast<native_handle_t*>(imported);
    if (outInfo && !inspectPrivateHandle(nh, outInfo)) {
        OPENC2_ERROR("Imported private_handle_t has invalid fd/size");
        holder->mapper->freeBuffer(nh);
        return nullptr;
    }
    return nh;
}

void OpenC2Gralloc::freeImportedBuffer(native_handle_t* importedHandle) {
    if (!importedHandle) return;
    auto* holder = static_cast<MapperHolder*>(mMapperImpl);
    if (!holder || holder->mapper == nullptr) return;
    holder->mapper->freeBuffer(importedHandle);
}

bool OpenC2Gralloc::extractLinearDmabuf(const C2ConstLinearBlock& block,
                                       int* outFd,
                                       uint32_t* outOffset,
                                       uint32_t* outSize,
                                       uint32_t* outAllocSize) {
    const C2Handle* h = block.handle();
    if (!h || h->numFds < 1 || h->data[0] < 0) {
        return false;
    }
    int fd = h->data[0];
    uint32_t offset = block.offset();
    uint32_t size = block.size();

    const uint64_t end = uint64_t{offset} + size;
    uint64_t allocSize = end;
    struct stat st {};
    if (::fstat(fd, &st) == 0 && st.st_size > 0) {
        allocSize = static_cast<uint64_t>(st.st_size);
    } else if (h->numInts >= 2) {
        uint64_t sz = static_cast<uint32_t>(h->data[h->numFds]) |
                      (static_cast<uint64_t>(static_cast<uint32_t>(h->data[h->numFds + 1])) << 32);
        if (sz != 0) allocSize = sz;
    }
    if (allocSize < end || allocSize > std::numeric_limits<uint32_t>::max()) return false;

    if (outFd) *outFd = fd;
    if (outOffset) *outOffset = offset;
    if (outSize) *outSize = size;
    if (outAllocSize) *outAllocSize = static_cast<uint32_t>(allocSize);
    return true;
}

}  // namespace openc2
