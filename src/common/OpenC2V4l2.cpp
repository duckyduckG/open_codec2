/*
 * Copyright (C) 2026 Aman <duckyduckg65@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND.
 * See LICENSE for the full license text.
 */

// Manage Venus device queues, codec controls and asynchronous driver events.

#define LOG_TAG "OpenC2V4l2"

#include "OpenC2V4l2.h"

#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <limits>

#include "OpenC2ColorUtils.h"
#include "OpenC2Debug.h"
#include "OpenC2Interface.h"

namespace openc2 {

namespace {

static int DefaultOpen(const char* path, int flags) { return ::open(path, flags); }
static int DefaultClose(int fd) { return ::close(fd); }
static int DefaultIoctl(int fd, unsigned long req, void* arg) { return ::ioctl(fd, req, arg); }
static int DefaultPpoll(struct pollfd* fds, unsigned long nfds,
                        const struct timespec* tmo, const sigset_t* sigmask) {
    return ::ppoll(fds, static_cast<nfds_t>(nfds), tmo, sigmask);
}
static int DefaultEventfd(unsigned int initval, int flags) { return ::eventfd(initval, flags); }
static ssize_t DefaultRead(int fd, void* buf, size_t count) { return ::read(fd, buf, count); }
static ssize_t DefaultWrite(int fd, const void* buf, size_t count) { return ::write(fd, buf, count); }

static std::vector<std::string> DefaultListVideoNodes() {
    std::vector<std::string> nodes;
    DIR* dir = ::opendir("/dev");
    if (!dir) return nodes;
    while (struct dirent* ent = ::readdir(dir)) {
        if (std::strncmp(ent->d_name, "video", 5) == 0 && ent->d_name[5] >= '0' &&
            ent->d_name[5] <= '9') {
            nodes.push_back(std::string("/dev/") + ent->d_name);
        }
    }
    ::closedir(dir);
    std::sort(nodes.begin(), nodes.end());
    return nodes;
}

static const V4l2Ops kDefaultOps = {
    &DefaultOpen,
    &DefaultClose,
    &DefaultIoctl,
    &DefaultPpoll,
    &DefaultEventfd,
    &DefaultRead,
    &DefaultWrite,
    &DefaultListVideoNodes,
};

static std::atomic<const V4l2Ops*> gActiveV4l2Ops{&kDefaultOps};

static uint32_t ClampFloatU32(float v, float scale, uint32_t maxVal) {
    if (!std::isfinite(v) || v <= 0.0f) return 0u;
    const double scaled = static_cast<double>(v) * static_cast<double>(scale);
    if (scaled >= static_cast<double>(maxVal)) return maxVal;
    return static_cast<uint32_t>(std::llround(scaled));
}

static enum v4l2_buf_type NormalizeSelectionType(enum v4l2_buf_type type) {
    if (type == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE) return V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (type == V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE) return V4L2_BUF_TYPE_VIDEO_OUTPUT;
    return type;
}

static bool ProbeNodeMatchesRole(int fd, const struct v4l2_capability& cap,
                                 bool isDecoder, V4l2BackendKind* outBackend) {
    const char* driver = reinterpret_cast<const char*>(cap.driver);
    const char* card = reinterpret_cast<const char*>(cap.card);
    const char* bus = reinterpret_cast<const char*>(cap.bus_info);
    const uint32_t caps = (cap.capabilities & V4L2_CAP_DEVICE_CAPS)
                              ? cap.device_caps
                              : cap.capabilities;
    if ((caps & V4L2_CAP_VIDEO_M2M_MPLANE) == 0 &&
        (caps & (V4L2_CAP_VIDEO_CAPTURE_MPLANE | V4L2_CAP_VIDEO_OUTPUT_MPLANE)) !=
            (V4L2_CAP_VIDEO_CAPTURE_MPLANE | V4L2_CAP_VIDEO_OUTPUT_MPLANE)) {
        return false;
    }

    if (std::strcmp(driver, "qcom-venus") == 0) {
        const size_t busLen = std::strlen(bus);
        const bool busDec = busLen >= 4 && std::strcmp(bus + busLen - 4, ":dec") == 0;
        const bool busEnc = busLen >= 4 && std::strcmp(bus + busLen - 4, ":enc") == 0;
        const bool cardDec = std::strstr(card, "decoder") != nullptr;
        const bool cardEnc = std::strstr(card, "encoder") != nullptr;
        if (isDecoder ? (busDec || cardDec) : (busEnc || cardEnc)) {
            *outBackend = V4l2BackendKind::MainlineVenus;
            return true;
        }
        return false;
    }

    if (std::strcmp(driver, "msm_vidc_driver") == 0) {
        const bool cardDec = std::strstr(card, "decoder") != nullptr;
        const bool cardEnc = std::strstr(card, "encoder") != nullptr;
        if (cardDec || cardEnc) {
            if (isDecoder == cardDec) {
                *outBackend = V4l2BackendKind::MsmVidc;
                return true;
            }
            return false;
        }
        // Fallback: probe OUTPUT_MPLANE format to distinguish decoder (compressed) vs encoder (raw).
        const auto& ops = GetV4l2Ops();
        struct v4l2_fmtdesc fdsc {};
        fdsc.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
        fdsc.index = 0;
        if (ops.ioctlFn(fd, VIDIOC_ENUM_FMT, &fdsc) == 0) {
            const bool outCompressed = (fdsc.flags & V4L2_FMT_FLAG_COMPRESSED) != 0;
            if (outCompressed == isDecoder) {
                *outBackend = V4l2BackendKind::MsmVidc;
                return true;
            }
        }
    }
    return false;
}

static bool IsMsmVidcControlId(uint32_t id) {
    return id >= V4L2_CID_MPEG_MSM_VIDC_BASE &&
           id < (V4L2_CID_MPEG_MSM_VIDC_BASE + 0x1000u);
}

static std::mutex gDiscoverCacheLock;
static bool gDecNodeCached = false;
static bool gEncNodeCached = false;
static V4l2NodeInfo gCachedDecNode {};
static V4l2NodeInfo gCachedEncNode {};

}  // namespace

const V4l2Ops& GetV4l2Ops() {
    const V4l2Ops* ops = gActiveV4l2Ops.load(std::memory_order_acquire);
    return ops ? *ops : kDefaultOps;
}

void SetV4l2OpsForTesting(const V4l2Ops* ops) {
    gActiveV4l2Ops.store(ops ? ops : &kDefaultOps, std::memory_order_release);
    std::lock_guard<std::mutex> lk(gDiscoverCacheLock);
    gDecNodeCached = false;
    gEncNodeCached = false;
    gCachedDecNode = {};
    gCachedEncNode = {};
}

V4l2NodeInfo V4l2Device::DiscoverNode(bool isDecoder) {
    {
        std::lock_guard<std::mutex> lk(gDiscoverCacheLock);
        if (isDecoder && gDecNodeCached) return gCachedDecNode;
        if (!isDecoder && gEncNodeCached) return gCachedEncNode;
    }

    const auto& ops = GetV4l2Ops();
    auto storeCache = [&](const V4l2NodeInfo& info) -> V4l2NodeInfo {
        if (info.valid()) {
            std::lock_guard<std::mutex> lk(gDiscoverCacheLock);
            if (isDecoder) {
                gCachedDecNode = info;
                gDecNodeCached = true;
            } else {
                gCachedEncNode = info;
                gEncNodeCached = true;
            }
        }
        return info;
    };

    // Fast path for downstream msm_vidc (/dev/video32 dec, /dev/video33 enc).
    const char* fastPath = isDecoder ? "/dev/video32" : "/dev/video33";
    int fd = ops.openFn(fastPath, O_RDWR | O_NONBLOCK);
    if (fd >= 0) {
        struct v4l2_capability cap {};
        V4l2BackendKind backend = V4l2BackendKind::Unknown;
        if (ops.ioctlFn(fd, VIDIOC_QUERYCAP, &cap) == 0) {
            if (ProbeNodeMatchesRole(fd, cap, isDecoder, &backend)) {
                ops.closeFn(fd);
                return storeCache({fastPath, backend});
            }
            // Legacy msm_vidc nodes that report msm_vidc_driver without card suffix.
            if (std::strcmp(reinterpret_cast<const char*>(cap.driver), "msm_vidc_driver") == 0) {
                ops.closeFn(fd);
                return storeCache({fastPath, V4l2BackendKind::MsmVidc});
            }
        }
        ops.closeFn(fd);
    }

    // Dynamic discovery for mainline qcom-venus (and non-standard node numbers).
    const std::vector<std::string> candidates = ops.listNodesFn ? ops.listNodesFn() : DefaultListVideoNodes();
    for (const auto& path : candidates) {
        if (path == fastPath) continue;
        fd = ops.openFn(path.c_str(), O_RDWR | O_NONBLOCK);
        if (fd < 0) continue;
        struct v4l2_capability cap {};
        V4l2BackendKind backend = V4l2BackendKind::Unknown;
        const bool ok = (ops.ioctlFn(fd, VIDIOC_QUERYCAP, &cap) == 0) &&
                        ProbeNodeMatchesRole(fd, cap, isDecoder, &backend);
        ops.closeFn(fd);
        if (ok) {
            return storeCache({path, backend});
        }
    }
    return {};
}

V4l2Device::~V4l2Device() {
    close();
}

bool V4l2Device::open(C2Component::kind_t kind) {
    const bool isDecoder = kind == C2Component::KIND_DECODER;
    const bool isEncoder = kind == C2Component::KIND_ENCODER;
    if (!isDecoder && !isEncoder) return false;

    close();
    mKind = kind;
    const auto& ops = GetV4l2Ops();

    V4l2NodeInfo node = DiscoverNode(isDecoder);
    const std::string devPath = node.valid() ? node.path
                                             : std::string(isDecoder ? "/dev/video32" : "/dev/video33");
    mFd = ops.openFn(devPath.c_str(), O_RDWR | O_NONBLOCK);
    if (mFd < 0) {
        OPENC2_ERROR("open(%s) failed: %s", devPath.c_str(), std::strerror(errno));
        return false;
    }

    struct v4l2_capability cap {};
    if (ops.ioctlFn(mFd, VIDIOC_QUERYCAP, &cap) != 0) {
        OPENC2_ERROR("VIDIOC_QUERYCAP(%s) failed: %s", devPath.c_str(), std::strerror(errno));
        close();
        return false;
    }
    const char* driver = reinterpret_cast<const char*>(cap.driver);
    if (std::strcmp(driver, "qcom-venus") == 0) {
        mBackend = V4l2BackendKind::MainlineVenus;
        mStopQueuesEos = false;
    } else {
        mBackend = V4l2BackendKind::MsmVidc;
        // msm_vidc queues an EOS marker on STOP and keeps both queues streaming.
        // Its command handler has no START operation.
        mStopQueuesEos = std::strcmp(driver, "msm_vidc_driver") == 0;
    }
    OPENC2_DEBUG("Opened %s (driver=%s card=%s backend=%s caps=0x%x)",
          devPath.c_str(), cap.driver, cap.card,
          mBackend == V4l2BackendKind::MainlineVenus ? "mainline-venus" : "msm-vidc",
          cap.capabilities);

    if (!subscribeEvents()) {
        OPENC2_WARN("Some V4L2 events could not be subscribed on %s", devPath.c_str());
    }

    mWakeupFd = ops.eventfdFn(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (mWakeupFd < 0) {
        OPENC2_ERROR("eventfd failed: %s", std::strerror(errno));
        close();
        return false;
    }
    return true;
}

void V4l2Device::close() {
    stopPollThread();
    const auto& ops = GetV4l2Ops();
    if (mFd >= 0) {
        if (mCaptureStreaming.load()) {
            streamOff(V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE);
            reqBufs(V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, 0);
        }
        if (mOutputStreaming.load()) {
            streamOff(V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE);
            reqBufs(V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, 0);
        }
        struct v4l2_event_subscription sub {};
        sub.type = V4L2_EVENT_ALL;
        ops.ioctlFn(mFd, VIDIOC_UNSUBSCRIBE_EVENT, &sub);
        ops.closeFn(mFd);
        mFd = -1;
    }
    if (mWakeupFd >= 0) {
        ops.closeFn(mWakeupFd);
        mWakeupFd = -1;
    }
    mBackend = V4l2BackendKind::Unknown;
    mOutputStreaming.store(false);
    mCaptureStreaming.store(false);
    mOutputNumPlanes.store(1);
    mCaptureNumPlanes.store(1);
}

bool V4l2Device::subscribeEvents() {
    const auto& ops = GetV4l2Ops();
    if (mBackend == V4l2BackendKind::MainlineVenus) {
        static const uint32_t kMainlineDecEvents[] = {
            V4L2_EVENT_SOURCE_CHANGE,
            V4L2_EVENT_EOS,
        };
        static const uint32_t kMainlineEncEvents[] = {
            V4L2_EVENT_EOS,
        };
        const uint32_t* list = (mKind == C2Component::KIND_DECODER) ? kMainlineDecEvents
                                                                    : kMainlineEncEvents;
        const size_t count = (mKind == C2Component::KIND_DECODER)
                                 ? (sizeof(kMainlineDecEvents) / sizeof(kMainlineDecEvents[0]))
                                 : (sizeof(kMainlineEncEvents) / sizeof(kMainlineEncEvents[0]));
        bool allOk = true;
        for (size_t i = 0; i < count; ++i) {
            struct v4l2_event_subscription sub {};
            sub.type = list[i];
            if (ops.ioctlFn(mFd, VIDIOC_SUBSCRIBE_EVENT, &sub) != 0) {
                allOk = false;
            }
        }
        return allOk;
    }

#ifdef OPENC2_MAINLINE
    return false;
#else
    static const uint32_t kDecEvents[] = {
        V4L2_EVENT_MSM_VIDC_FLUSH_DONE,
        V4L2_EVENT_MSM_VIDC_PORT_SETTINGS_CHANGED_INSUFFICIENT,
        V4L2_EVENT_MSM_VIDC_PORT_SETTINGS_CHANGED_SUFFICIENT,
        V4L2_EVENT_MSM_VIDC_RELEASE_BUFFER_REFERENCE,
        V4L2_EVENT_MSM_VIDC_RELEASE_UNQUEUED_BUFFER,
        V4L2_EVENT_MSM_VIDC_SYS_ERROR,
        V4L2_EVENT_MSM_VIDC_HW_OVERLOAD,
        V4L2_EVENT_MSM_VIDC_MAX_CLIENTS,
        V4L2_EVENT_MSM_VIDC_HW_UNSUPPORTED,
        V4L2_EVENT_SOURCE_CHANGE,
    };
    static const uint32_t kEncEvents[] = {
        V4L2_EVENT_MSM_VIDC_FLUSH_DONE,
        V4L2_EVENT_MSM_VIDC_SYS_ERROR,
        V4L2_EVENT_MSM_VIDC_HW_OVERLOAD,
        V4L2_EVENT_MSM_VIDC_MAX_CLIENTS,
        V4L2_EVENT_MSM_VIDC_HW_UNSUPPORTED,
    };

    const uint32_t* list = mKind == C2Component::KIND_DECODER ? kDecEvents : kEncEvents;
    size_t count = mKind == C2Component::KIND_DECODER ? (sizeof(kDecEvents) / sizeof(kDecEvents[0]))
                              : (sizeof(kEncEvents) / sizeof(kEncEvents[0]));
    bool allOk = true;
    for (size_t i = 0; i < count; ++i) {
        struct v4l2_event_subscription sub {};
        sub.type = list[i];
        if (ops.ioctlFn(mFd, VIDIOC_SUBSCRIBE_EVENT, &sub) != 0) {
            allOk = false;
        }
    }
    return allOk;
#endif
}

bool V4l2Device::setCtrl(uint32_t id, int32_t value) {
    if (mFd < 0) return false;
    if (mBackend == V4l2BackendKind::MainlineVenus && IsMsmVidcControlId(id)) {
        return false;
    }
    const auto& ops = GetV4l2Ops();
    struct v4l2_control ctrl {};
    ctrl.id = id;
    ctrl.value = value;
    if (ops.ioctlFn(mFd, VIDIOC_S_CTRL, &ctrl) == 0) return true;

    // Retry once before the frame is queued. Leave unsupported controls alone.
    if ((id == V4L2_CID_MPEG_VIDEO_BITRATE || id == V4L2_CID_MPEG_VIDEO_BITRATE_MODE ||
#ifndef OPENC2_MAINLINE
         id == V4L2_CID_MPEG_VIDC_COMPRESSION_QUALITY ||
#endif
         id == V4L2_CID_MPEG_VIDEO_CONSTANT_QUALITY ||
         id == V4L2_CID_MPEG_VIDEO_FORCE_KEY_FRAME) &&
        (errno == EINTR || errno == EAGAIN || errno == EBUSY || errno == EIO)) {
        OPENC2_DEBUG("Retry VIDIOC_S_CTRL id=0x%x errno=%d", id, errno);
        ctrl.value = value;
        if (ops.ioctlFn(mFd, VIDIOC_S_CTRL, &ctrl) == 0) return true;
    }
    OPENC2_WARN("VIDIOC_S_CTRL(id=0x%x, val=%d) failed: %s", id, value, std::strerror(errno));
    return false;
}

bool V4l2Device::setCtrl64(uint32_t id, int64_t value) {
    if (mFd < 0) return false;
    if (mBackend == V4l2BackendKind::MainlineVenus && IsMsmVidcControlId(id)) {
        return false;
    }
    struct v4l2_ext_control ctrl {};
    ctrl.id = id;
    ctrl.value64 = value;
    struct v4l2_ext_controls ext {};
    ext.which = V4L2_CTRL_WHICH_CUR_VAL;
    ext.count = 1;
    ext.controls = &ctrl;
    return GetV4l2Ops().ioctlFn(mFd, VIDIOC_S_EXT_CTRLS, &ext) == 0;
}

bool V4l2Device::setIntraRefreshPeriod(int32_t frames, bool preferCyclic) {
    if (mFd < 0 || frames <= 0) return false;

    if (mBackend == V4l2BackendKind::MainlineVenus) {
        const int32_t mode = preferCyclic
                                 ? V4L2_CID_MPEG_VIDEO_INTRA_REFRESH_PERIOD_TYPE_CYCLIC
                                 : V4L2_CID_MPEG_VIDEO_INTRA_REFRESH_PERIOD_TYPE_RANDOM;
        (void)setCtrl(V4L2_CID_MPEG_VIDEO_INTRA_REFRESH_PERIOD_TYPE, mode);
        struct v4l2_queryctrl info {};
        if (!queryCtrl(V4L2_CID_MPEG_VIDEO_INTRA_REFRESH_PERIOD, &info) ||
            (info.flags & V4L2_CTRL_FLAG_DISABLED) ||
            frames < info.minimum || frames > info.maximum) {
            return false;
        }
        return setCtrl(V4L2_CID_MPEG_VIDEO_INTRA_REFRESH_PERIOD, frames);
    }

#ifdef OPENC2_MAINLINE
    return false;
#else
    const auto& ops = GetV4l2Ops();
    // Old VIDC logs an error for every missing QUERYCTRL. S_CTRL rejects
    // unsupported types without that noise and returns the selected value.
    const auto selectType = [this, &ops](int32_t type) {
        struct v4l2_control ctrl {};
        ctrl.id = V4L2_CID_MPEG_VIDEO_VIDC_INTRA_REFRESH_TYPE;
        ctrl.value = type;
        return ops.ioctlFn(mFd, VIDIOC_S_CTRL, &ctrl) == 0 && ctrl.value == type;
    };
    const bool cyclic = preferCyclic && selectType(V4L2_MPEG_VIDEO_VIDC_INTRA_REFRESH_CYCLIC);
    const bool split = cyclic || selectType(V4L2_MPEG_VIDEO_VIDC_INTRA_REFRESH_RANDOM);
    // Both controls take frames. The old cyclic control takes macroblocks.
    const uint32_t id = split ? V4L2_CID_MPEG_VIDC_INTRA_REFRESH_PERIOD
                              : V4L2_CID_MPEG_VIDC_VIDEO_INTRA_REFRESH_RANDOM;
    struct v4l2_queryctrl info {};
    if (!queryCtrl(id, &info) || (info.flags & V4L2_CTRL_FLAG_DISABLED) ||
        frames < info.minimum || frames > info.maximum || !setCtrl(id, frames)) {
        return false;
    }
    OPENC2_INFO("Intra refresh: %s, %d frames", cyclic ? "cyclic" : "random", frames);
    return true;
#endif
}

bool V4l2Device::getCtrl(uint32_t id, int32_t* outValue) {
    if (mFd < 0 || !outValue) return false;
    if (mBackend == V4l2BackendKind::MainlineVenus && IsMsmVidcControlId(id)) {
        return false;
    }
    struct v4l2_control ctrl {};
    ctrl.id = id;
    if (GetV4l2Ops().ioctlFn(mFd, VIDIOC_G_CTRL, &ctrl) != 0) {
        return false;
    }
    *outValue = ctrl.value;
    return true;
}

bool V4l2Device::queryCtrl(uint32_t id, struct v4l2_queryctrl* outQc) {
    if (mFd < 0 || !outQc) return false;
    if (mBackend == V4l2BackendKind::MainlineVenus && IsMsmVidcControlId(id)) {
        return false;
    }
    std::memset(outQc, 0, sizeof(*outQc));
    outQc->id = id;
    return GetV4l2Ops().ioctlFn(mFd, VIDIOC_QUERYCTRL, outQc) == 0;
}

bool V4l2Device::setFmt(enum v4l2_buf_type type, uint32_t width, uint32_t height,
                        uint32_t pixelformat, struct v4l2_format* outFmt,
                        const V4l2Colorimetry* colorimetry) {
    if (mFd < 0) return false;
    struct v4l2_format fmt {};
    fmt.type = type;
    fmt.fmt.pix_mp.width = width;
    fmt.fmt.pix_mp.height = height;
    fmt.fmt.pix_mp.pixelformat = pixelformat;
    fmt.fmt.pix_mp.field = V4L2_FIELD_NONE;
    if (colorimetry) {
        fmt.fmt.pix_mp.colorspace = colorimetry->colorspace;
        fmt.fmt.pix_mp.ycbcr_enc = colorimetry->ycbcrEnc;
        fmt.fmt.pix_mp.quantization = colorimetry->quantization;
        fmt.fmt.pix_mp.xfer_func = colorimetry->xferFunc;
    }
    if (GetV4l2Ops().ioctlFn(mFd, VIDIOC_S_FMT, &fmt) != 0) {
        OPENC2_ERROR("VIDIOC_S_FMT(type=%d, %ux%u, fmt=%s(0x%x)) failed: %s",
              static_cast<int>(type), width, height, V4l2PixFmtName(pixelformat),
              pixelformat, std::strerror(errno));
        return false;
    }
    if (outFmt) {
        *outFmt = fmt;
    }
    return true;
}

bool V4l2Device::getFmt(enum v4l2_buf_type type, struct v4l2_format* outFmt) {
    if (mFd < 0 || !outFmt) return false;
    struct v4l2_format fmt {};
    fmt.type = type;
    if (GetV4l2Ops().ioctlFn(mFd, VIDIOC_G_FMT, &fmt) != 0) {
        OPENC2_ERROR("VIDIOC_G_FMT(type=%d) failed: %s", static_cast<int>(type), std::strerror(errno));
        return false;
    }
    *outFmt = fmt;
    return true;
}

bool V4l2Device::getCrop(enum v4l2_buf_type type, uint32_t* left, uint32_t* top,
                         uint32_t* width, uint32_t* height) {
    if (mFd < 0) return false;
    const auto& ops = GetV4l2Ops();
    const enum v4l2_buf_type selType = NormalizeSelectionType(type);
    struct v4l2_selection sel {};
    sel.type = selType;
    sel.target = V4L2_SEL_TGT_COMPOSE;
    if (ops.ioctlFn(mFd, VIDIOC_G_SELECTION, &sel) == 0 && sel.r.width > 0 && sel.r.height > 0) {
        if (left) *left = static_cast<uint32_t>(std::max<int32_t>(0, sel.r.left));
        if (top) *top = static_cast<uint32_t>(std::max<int32_t>(0, sel.r.top));
        if (width) *width = sel.r.width;
        if (height) *height = sel.r.height;
        return true;
    }
    struct v4l2_crop crop {};
    crop.type = selType;
    if (ops.ioctlFn(mFd, VIDIOC_G_CROP, &crop) == 0 && crop.c.width > 0 && crop.c.height > 0) {
        if (left) *left = static_cast<uint32_t>(std::max<int32_t>(0, crop.c.left));
        if (top) *top = static_cast<uint32_t>(std::max<int32_t>(0, crop.c.top));
        if (width) *width = crop.c.width;
        if (height) *height = crop.c.height;
        return true;
    }
    return false;
}

bool V4l2Device::setCrop(enum v4l2_buf_type type, uint32_t left, uint32_t top,
                         uint32_t width, uint32_t height) {
    if (mFd < 0 || width == 0 || height == 0) return false;
    const auto& ops = GetV4l2Ops();
    const enum v4l2_buf_type selType = NormalizeSelectionType(type);
    struct v4l2_selection sel {};
    sel.type = selType;
    sel.target = V4L2_SEL_TGT_CROP;
    sel.r.left = static_cast<int32_t>(left);
    sel.r.top = static_cast<int32_t>(top);
    sel.r.width = width;
    sel.r.height = height;
    if (ops.ioctlFn(mFd, VIDIOC_S_SELECTION, &sel) == 0) {
        return true;
    }
    struct v4l2_crop crop {};
    crop.type = selType;
    crop.c = sel.r;
    return ops.ioctlFn(mFd, VIDIOC_S_CROP, &crop) == 0;
}

bool V4l2Device::setEncHdrStaticInfo(const C2HdrStaticMetadataStruct& hdr) {
    if (mFd < 0) return false;
    const auto& m = hdr.mastering;
    if (m.maxLuminance <= 0.0f && hdr.maxCll <= 0.0f && hdr.maxFall <= 0.0f) {
        return true;
    }
    if (mBackend == V4l2BackendKind::MainlineVenus) {
        const auto& ops = GetV4l2Ops();
        bool ok = true;
        if (m.maxLuminance > 0.0f) {
            struct v4l2_ctrl_hdr10_mastering_display md {};
            // V4L2 mastering display primaries order: R=0, G=1, B=2 in 1/50000 units.
            md.display_primaries_x[0] = static_cast<uint16_t>(ClampFloatU32(m.red.x, 50000.0f, 50000u));
            md.display_primaries_y[0] = static_cast<uint16_t>(ClampFloatU32(m.red.y, 50000.0f, 50000u));
            md.display_primaries_x[1] = static_cast<uint16_t>(ClampFloatU32(m.green.x, 50000.0f, 50000u));
            md.display_primaries_y[1] = static_cast<uint16_t>(ClampFloatU32(m.green.y, 50000.0f, 50000u));
            md.display_primaries_x[2] = static_cast<uint16_t>(ClampFloatU32(m.blue.x, 50000.0f, 50000u));
            md.display_primaries_y[2] = static_cast<uint16_t>(ClampFloatU32(m.blue.y, 50000.0f, 50000u));
            md.white_point_x = static_cast<uint16_t>(ClampFloatU32(m.white.x, 50000.0f, 50000u));
            md.white_point_y = static_cast<uint16_t>(ClampFloatU32(m.white.y, 50000.0f, 50000u));
            md.max_display_mastering_luminance = ClampFloatU32(m.maxLuminance, 10000.0f, 0xFFFFFFFFu);
            md.min_display_mastering_luminance = ClampFloatU32(m.minLuminance, 10000.0f, 0xFFFFFFFFu);

            struct v4l2_ext_control ctrl {};
            ctrl.id = V4L2_CID_COLORIMETRY_HDR10_MASTERING_DISPLAY;
            ctrl.size = sizeof(md);
            ctrl.ptr = &md;
            struct v4l2_ext_controls ext {};
            ext.which = V4L2_CTRL_WHICH_CUR_VAL;
            ext.count = 1;
            ext.controls = &ctrl;
            if (ops.ioctlFn(mFd, VIDIOC_S_EXT_CTRLS, &ext) != 0) ok = false;
        }
        if (hdr.maxCll > 0.0f || hdr.maxFall > 0.0f) {
            struct v4l2_ctrl_hdr10_cll_info cll {};
            cll.max_content_light_level = static_cast<uint16_t>(ClampFloatU32(hdr.maxCll, 1.0f, 0xFFFFu));
            cll.max_pic_average_light_level = static_cast<uint16_t>(ClampFloatU32(hdr.maxFall, 1.0f, 0xFFFFu));

            struct v4l2_ext_control ctrl {};
            ctrl.id = V4L2_CID_COLORIMETRY_HDR10_CLL_INFO;
            ctrl.size = sizeof(cll);
            ctrl.ptr = &cll;
            struct v4l2_ext_controls ext {};
            ext.which = V4L2_CTRL_WHICH_CUR_VAL;
            ext.count = 1;
            ext.controls = &ctrl;
            if (ops.ioctlFn(mFd, VIDIOC_S_EXT_CTRLS, &ext) != 0) ok = false;
        }
        return ok;
    }

#ifdef OPENC2_MAINLINE
    return false;
#else
    const uint32_t types[12] = {
        MSM_VIDC_RGB_PRIMARY_00, MSM_VIDC_RGB_PRIMARY_01,
        MSM_VIDC_RGB_PRIMARY_10, MSM_VIDC_RGB_PRIMARY_11,
        MSM_VIDC_RGB_PRIMARY_20, MSM_VIDC_RGB_PRIMARY_21,
        MSM_VIDC_WHITEPOINT_X,   MSM_VIDC_WHITEPOINT_Y,
        MSM_VIDC_MAX_DISP_LUM,   MSM_VIDC_MIN_DISP_LUM,
        MSM_VIDC_RGB_MAX_CLL,    MSM_VIDC_RGB_MAX_FLL,
    };
    // SMPTE ST 2086 / Venus mastering display primaries order: G=0, B=1, R=2 in 1/50000 units
    const uint32_t vals[12] = {
        ClampFloatU32(m.green.x, 50000.0f, 50000u),
        ClampFloatU32(m.green.y, 50000.0f, 50000u),
        ClampFloatU32(m.blue.x, 50000.0f, 50000u),
        ClampFloatU32(m.blue.y, 50000.0f, 50000u),
        ClampFloatU32(m.red.x, 50000.0f, 50000u),
        ClampFloatU32(m.red.y, 50000.0f, 50000u),
        ClampFloatU32(m.white.x, 50000.0f, 50000u),
        ClampFloatU32(m.white.y, 50000.0f, 50000u),
        ClampFloatU32(m.maxLuminance, 10000.0f, 0x0FFFFFFFu),
        ClampFloatU32(m.minLuminance, 10000.0f, 0x0FFFFFFFu),
        ClampFloatU32(hdr.maxCll, 1.0f, 0xFFFFu),
        ClampFloatU32(hdr.maxFall, 1.0f, 0xFFFFu),
    };
    bool ok = true;
    for (int i = 0; i < 12; ++i) {
        int32_t packed = static_cast<int32_t>((vals[i] & 0x0FFFFFFFu) | (types[i] << 28));
        if (!setCtrl(V4L2_CID_MPEG_VIDC_VENC_HDR_INFO, packed)) {
            ok = false;
        }
    }
    return ok;
#endif
}

bool V4l2Device::setEncSarInfo(uint32_t sarWidth, uint32_t sarHeight) {
    if (mFd < 0 || sarWidth == 0 || sarHeight == 0) return false;
    if (mBackend == V4l2BackendKind::MainlineVenus) return false;
    // Configure VUI sample aspect ratio (SAR) via V4L2 SAR controls.
    struct v4l2_ext_control ctrls[2] {};
    ctrls[0].id = V4L2_CID_MPEG_VIDEO_H264_VUI_EXT_SAR_WIDTH;
    ctrls[0].value = static_cast<int32_t>(sarWidth);
    ctrls[1].id = V4L2_CID_MPEG_VIDEO_H264_VUI_EXT_SAR_HEIGHT;
    ctrls[1].value = static_cast<int32_t>(sarHeight);

    struct v4l2_ext_controls ext {};
    ext.ctrl_class = V4L2_CTRL_CLASS_MPEG;
    ext.count = 2;
    ext.controls = ctrls;
    return GetV4l2Ops().ioctlFn(mFd, VIDIOC_S_EXT_CTRLS, &ext) == 0;
}

bool V4l2Device::setFrameRate(float fps) {
    if (mFd < 0 || !std::isfinite(fps) || fps <= 0.0f) return false;
    fps = std::min(fps, 10000.0f);
#ifndef OPENC2_MAINLINE
    if (mBackend != V4l2BackendKind::MainlineVenus) {
        const int32_t q16 = static_cast<int32_t>(fps * 65536.0f);
        if (q16 != 0 && setCtrl(V4L2_CID_MPEG_VIDC_VIDEO_FRAME_RATE, q16)) return true;
    }
#endif

    struct v4l2_streamparm sp {};
    const uint32_t den = static_cast<uint32_t>(fps * 1000.0f);
    if (den == 0) return false;
    if (mKind == C2Component::KIND_DECODER) {
        sp.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        sp.parm.capture.timeperframe.numerator = 1000;
        sp.parm.capture.timeperframe.denominator = den;
    } else {
        sp.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
        sp.parm.output.timeperframe.numerator = 1000;
        sp.parm.output.timeperframe.denominator = den;
    }
    return GetV4l2Ops().ioctlFn(mFd, VIDIOC_S_PARM, &sp) == 0;
}

bool V4l2Device::setOperatingRate(float fps) {
    if (std::isnan(fps) || fps <= 0.0f) return false;
#ifdef OPENC2_MAINLINE
    return true;
#else
    if (mBackend == V4l2BackendKind::MainlineVenus) return true;
    constexpr auto kTurbo = std::numeric_limits<int32_t>::max();
    const double encoded = static_cast<double>(fps) * 65536.0;
    const int32_t rate = encoded >= kTurbo ? kTurbo : static_cast<int32_t>(encoded);
    return rate > 0 && setCtrl(V4L2_CID_MPEG_VIDC_VIDEO_OPERATING_RATE, rate);
#endif
}

bool V4l2Device::reqBufs(enum v4l2_buf_type type, uint32_t count, uint32_t* actualCount) {
    if (mFd < 0) return false;
    struct v4l2_requestbuffers req {};
    req.count = count;
    req.type = type;
    req.memory = V4L2_MEMORY_DMABUF;
    if (GetV4l2Ops().ioctlFn(mFd, VIDIOC_REQBUFS, &req) != 0) {
        OPENC2_ERROR("VIDIOC_REQBUFS(type=%d, count=%u) failed: %s",
              static_cast<int>(type), count, std::strerror(errno));
        return false;
    }
    if (actualCount) {
        *actualCount = req.count;
    }
    return true;
}

bool V4l2Device::qBufOutput(uint32_t index, int fd, uint32_t dataOffset, uint32_t payloadLen,
                            uint32_t allocLen, int64_t timestampUs, uint32_t flags, uint32_t tag1,
                            int extraFd, uint32_t extraPayloadLen, uint32_t extraAllocLen) {
    if (mFd < 0 || fd < 0 || dataOffset > allocLen || payloadLen > allocLen - dataOffset) {
        return false;
    }
    struct v4l2_buffer buf {};
    struct v4l2_plane planes[2] {};
    const uint32_t numPlanes = (mBackend != V4l2BackendKind::MainlineVenus &&
                                extraFd >= 0 && extraAllocLen > 0)
                                   ? 2u
                                   : 1u;
    buf.index = index;
    buf.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    buf.memory = V4L2_MEMORY_DMABUF;
    buf.length = numPlanes;
    buf.m.planes = planes;
    buf.flags = flags;
    int64_t sec = timestampUs / 1000000LL;
    int64_t usec = timestampUs % 1000000LL;
    if (usec < 0) {
        usec += 1000000LL;
        --sec;
    }
    buf.timestamp.tv_sec = static_cast<time_t>(sec);
    buf.timestamp.tv_usec = static_cast<suseconds_t>(usec);

    planes[0].m.fd = fd;
    planes[0].data_offset = dataOffset;
    planes[0].bytesused = dataOffset + payloadLen;
    planes[0].length = allocLen;
#ifndef OPENC2_MAINLINE
    if (mBackend != V4l2BackendKind::MainlineVenus) {
        planes[0].reserved[MSM_VIDC_INPUT_TAG_1] = tag1;
    }
#else
    (void)tag1;
#endif

    if (numPlanes == 2u) {
        planes[1].m.fd = extraFd;
        planes[1].data_offset = 0;
        planes[1].bytesused = std::min(extraPayloadLen, extraAllocLen);
        planes[1].length = extraAllocLen;
    }

    if (GetV4l2Ops().ioctlFn(mFd, VIDIOC_QBUF, &buf) != 0) {
        OPENC2_ERROR("VIDIOC_QBUF(OUT idx=%u fd=%d off=%u len=%u alloc=%u flags=0x%x planes=%u) failed: %s",
              index, fd, dataOffset, payloadLen, planes[0].length, flags, numPlanes,
              std::strerror(errno));
        return false;
    }
    mOutputNumPlanes.store(numPlanes);
    return true;
}

bool V4l2Device::qBufCapture(uint32_t index, int fd, uint32_t allocLen,
                             int extraFd, uint32_t extraLen) {
    if (mFd < 0 || fd < 0) return false;
    struct v4l2_buffer buf {};
    struct v4l2_plane planes[2] {};
    const uint32_t numPlanes = (mBackend != V4l2BackendKind::MainlineVenus &&
                                extraFd >= 0 && extraLen > 0 && mCaptureNumPlanes.load() >= 2)
                                   ? 2u
                                   : 1u;

    buf.index = index;
    buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    buf.memory = V4L2_MEMORY_DMABUF;
    buf.length = numPlanes;
    buf.m.planes = planes;

    planes[0].m.fd = fd;
    planes[0].data_offset = 0;
    planes[0].bytesused = 0;
    planes[0].length = allocLen;

    if (numPlanes == 2) {
        planes[1].m.fd = extraFd;
        planes[1].data_offset = 0;
        planes[1].bytesused = 0;
        planes[1].length = extraLen;
    }

    if (GetV4l2Ops().ioctlFn(mFd, VIDIOC_QBUF, &buf) != 0) {
        OPENC2_ERROR("VIDIOC_QBUF(CAP idx=%u fd=%d len=%u extraFd=%d extraLen=%u planes=%u) failed: %s",
              index, fd, allocLen, extraFd, extraLen, numPlanes, std::strerror(errno));
        return false;
    }
    return true;
}

bool V4l2Device::streamOn(enum v4l2_buf_type type) {
    if (mFd < 0) return false;
    auto& flag = (type == V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE) ? mOutputStreaming : mCaptureStreaming;
    if (flag.load()) return true;
    int t = static_cast<int>(type);
    if (GetV4l2Ops().ioctlFn(mFd, VIDIOC_STREAMON, &t) != 0) {
        OPENC2_ERROR("VIDIOC_STREAMON(type=%d) failed: %s", t, std::strerror(errno));
        return false;
    }
    OPENC2_DLOG(V4l2, "streamOn kind=%d type=%d", int(mKind), int(type));
    flag.store(true);
    return true;
}

bool V4l2Device::streamOff(enum v4l2_buf_type type) {
    if (mFd < 0) return false;
    auto& flag = (type == V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE) ? mOutputStreaming : mCaptureStreaming;
    if (!flag.load()) return true;
    flag.store(false);
    int t = static_cast<int>(type);
    if (GetV4l2Ops().ioctlFn(mFd, VIDIOC_STREAMOFF, &t) != 0) {
        flag.store(true);
        OPENC2_WARN("VIDIOC_STREAMOFF(type=%d) failed: %s", t, std::strerror(errno));
        return false;
    }
    OPENC2_DLOG(V4l2, "streamOff kind=%d type=%d", int(mKind), int(type));
    return true;
}

bool V4l2Device::isStreaming(enum v4l2_buf_type type) const {
    return (type == V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE)
               ? mOutputStreaming.load()
               : mCaptureStreaming.load();
}

bool V4l2Device::flush(uint32_t flushFlags) {
    if (mFd < 0) return false;
    if (mBackend == V4l2BackendKind::MainlineVenus) {
        // Mainline qcom-venus has no V4L2_CMD_FLUSH; flush synchronously via STREAMOFF.
        bool ok = true;
        if ((flushFlags & V4L2_CMD_FLUSH_OUTPUT) && mOutputStreaming.load()) {
            ok = streamOff(V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE) && ok;
        }
        if ((flushFlags & V4L2_CMD_FLUSH_CAPTURE) && mCaptureStreaming.load()) {
            ok = streamOff(V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE) && ok;
        }
        OPENC2_DLOG(V4l2, "mainline flush kind=%d flags=0x%x ok=%d", int(mKind), flushFlags, ok ? 1 : 0);
        return ok;
    }
    const auto& ops = GetV4l2Ops();
    if (mKind == C2Component::KIND_DECODER) {
        struct v4l2_decoder_cmd cmd {};
        cmd.cmd = V4L2_CMD_FLUSH;
        cmd.flags = flushFlags;
        if (ops.ioctlFn(mFd, VIDIOC_DECODER_CMD, &cmd) != 0) {
            OPENC2_WARN("VIDIOC_DECODER_CMD(FLUSH 0x%x) failed: %s", flushFlags, std::strerror(errno));
            return false;
        }
    } else if (mKind == C2Component::KIND_ENCODER) {
        struct v4l2_encoder_cmd cmd {};
        cmd.cmd = V4L2_CMD_FLUSH;
        cmd.flags = flushFlags;
        if (ops.ioctlFn(mFd, VIDIOC_ENCODER_CMD, &cmd) != 0) {
            OPENC2_WARN("VIDIOC_ENCODER_CMD(FLUSH 0x%x) failed: %s", flushFlags, std::strerror(errno));
            return false;
        }
    }
    OPENC2_DLOG(V4l2, "flush kind=%d flags=0x%x", int(mKind), flushFlags);
    return true;
}

bool V4l2Device::sendStopCmd() {
    if (mFd < 0) return false;
    OPENC2_DLOG(V4l2, "sendStopCmd kind=%d streaming=%d", int(mKind), mOutputStreaming.load());
    // Ensure OUTPUT_MPLANE is streaming before issuing STOP.
    if (!mOutputStreaming.load()) {
        if (!streamOn(V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE)) {
            return false;
        }
    }
    const auto& ops = GetV4l2Ops();
    if (mKind == C2Component::KIND_DECODER) {
        struct v4l2_decoder_cmd cmd {};
        cmd.cmd = V4L2_DEC_CMD_STOP;
        if (ops.ioctlFn(mFd, VIDIOC_DECODER_CMD, &cmd) != 0) {
            OPENC2_ERROR("VIDIOC_DECODER_CMD(STOP) failed: %s", std::strerror(errno));
            return false;
        }
    } else if (mKind == C2Component::KIND_ENCODER) {
        struct v4l2_encoder_cmd cmd {};
        cmd.cmd = V4L2_ENC_CMD_STOP;
        if (ops.ioctlFn(mFd, VIDIOC_ENCODER_CMD, &cmd) != 0) {
            OPENC2_ERROR("VIDIOC_ENCODER_CMD(STOP) failed: %s", std::strerror(errno));
            return false;
        }
    }
    return true;
}

bool V4l2Device::sendStartCmd() {
    if (mFd < 0) return false;
    if (mStopQueuesEos) return true;
    const auto& ops = GetV4l2Ops();
    if (mKind == C2Component::KIND_DECODER) {
        struct v4l2_decoder_cmd cmd {};
        cmd.cmd = V4L2_DEC_CMD_START;
        if (ops.ioctlFn(mFd, VIDIOC_DECODER_CMD, &cmd) != 0) {
            OPENC2_DEBUG("VIDIOC_DECODER_CMD(START) returned: %s", std::strerror(errno));
            return false;
        }
    } else if (mKind == C2Component::KIND_ENCODER) {
        struct v4l2_encoder_cmd cmd {};
        cmd.cmd = V4L2_ENC_CMD_START;
        if (ops.ioctlFn(mFd, VIDIOC_ENCODER_CMD, &cmd) != 0) {
            OPENC2_DEBUG("VIDIOC_ENCODER_CMD(START) returned: %s", std::strerror(errno));
            return false;
        }
    }
    return true;
}

void V4l2Device::setCaptureNumPlanes(uint32_t numPlanes) {
    if (mBackend == V4l2BackendKind::MainlineVenus) {
        mCaptureNumPlanes.store(1u);
        return;
    }
    mCaptureNumPlanes.store(std::max<uint32_t>(1u, std::min<uint32_t>(2u, numPlanes)));
}

bool V4l2Device::startPollThread(V4l2PollCallbacks cbs, uint32_t captureNumPlanes) {
    stopPollThread();
    if (mFd < 0 || mWakeupFd < 0) return false;
    mCbs = std::move(cbs);
    setCaptureNumPlanes(captureNumPlanes);
    mPollStop.store(false);
    // Drain any stale wakeup count
    const auto& ops = GetV4l2Ops();
    uint64_t val = 0;
    while (ops.readFn(mWakeupFd, &val, sizeof(val)) > 0) {}
    mPollThread = std::thread(&V4l2Device::pollLoop, this);
    return true;
}

void V4l2Device::stopPollThread() {
    mPollStop.store(true);
    if (mWakeupFd >= 0) {
        uint64_t one = 1;
        ssize_t unused = GetV4l2Ops().writeFn(mWakeupFd, &one, sizeof(one));
        (void)unused;
    }
    if (mPollThread.joinable()) {
        mPollThread.join();
    }
}

bool V4l2Device::dequeueBuffer(v4l2_buf_type type, uint32_t numPlanes, V4l2DqBufEvent& ev) {
    struct v4l2_buffer buf {};
    struct v4l2_plane planes[2] {};
    buf.type = type;
    buf.memory = V4L2_MEMORY_DMABUF;
    buf.length = numPlanes;
    buf.m.planes = planes;
    if (GetV4l2Ops().ioctlFn(mFd, VIDIOC_DQBUF, &buf) != 0) return false;

    ev.index = buf.index;
    ev.flags = buf.flags;
    const int64_t sec = static_cast<int64_t>(buf.timestamp.tv_sec);
    constexpr int64_t kMaxSec = (std::numeric_limits<int64_t>::max() / 1000000LL) - 1;
    constexpr int64_t kMinSec = (std::numeric_limits<int64_t>::min() / 1000000LL) + 1;
    const int64_t clampedSec = std::clamp(sec, kMinSec, kMaxSec);
    ev.timestampUs = clampedSec * 1000000LL + static_cast<int64_t>(buf.timestamp.tv_usec);
    ev.numPlanes = std::min<uint32_t>(2u, buf.length);
    for (uint32_t p = 0; p < ev.numPlanes; ++p) {
        ev.planes[p].bytesused = planes[p].bytesused;
        ev.planes[p].length = planes[p].length;
        ev.planes[p].dataOffset = planes[p].data_offset;
        ev.planes[p].fd = planes[p].m.fd;
#ifndef OPENC2_MAINLINE
        if (mBackend != V4l2BackendKind::MainlineVenus) {
            ev.planes[p].tag1 = planes[p].reserved[MSM_VIDC_INPUT_TAG_1];
            ev.planes[p].tag2 = planes[p].reserved[MSM_VIDC_INPUT_TAG_1 + 1];
        } else
#endif
        {
            ev.planes[p].tag1 = 0;
            ev.planes[p].tag2 = 0;
        }
    }
    return true;
}

void V4l2Device::pollLoop() {
    ::prctl(PR_SET_NAME, reinterpret_cast<unsigned long>(
        mKind == C2Component::KIND_DECODER ? "C2V4l2DecPoll" : "C2V4l2EncPoll"), 0, 0, 0);

    const auto& ops = GetV4l2Ops();
    struct pollfd pfds[2] {};
    pfds[0].fd = mFd;
    pfds[0].events = POLLIN | POLLOUT | POLLRDNORM | POLLWRNORM | POLLPRI | POLLERR;
    pfds[1].fd = mWakeupFd;
    pfds[1].events = POLLIN | POLLERR;

    while (!mPollStop.load()) {
        struct timespec ts {};
        ts.tv_sec = 0;
        ts.tv_nsec = 100 * 1000 * 1000;  // 100ms poll timeout
        int rc = ops.ppollFn(pfds, 2, &ts, nullptr);
        if (rc < 0) {
            if (errno == EINTR || errno == EAGAIN) continue;
            OPENC2_ERROR("ppoll failed: %s", std::strerror(errno));
            if (!mPollStop.load() && mCbs.onFatalError) {
                mCbs.onFatalError(V4L2_EVENT_MSM_VIDC_SYS_ERROR);
            }
            break;
        }
        if (rc == 0) continue;

        if (pfds[1].revents & (POLLIN | POLLERR)) {
            uint64_t val = 0;
            ssize_t unused = ops.readFn(mWakeupFd, &val, sizeof(val));
            (void)unused;
            if (mPollStop.load()) break;
        }

        if (mPollStop.load()) break;
        if ((pfds[0].revents | pfds[1].revents) & (POLLHUP | POLLNVAL)) {
            OPENC2_ERROR("V4L2 poll descriptor lost (video=0x%x wakeup=0x%x)",
                  pfds[0].revents, pfds[1].revents);
            if (mCbs.onFatalError) mCbs.onFatalError(V4L2_EVENT_MSM_VIDC_SYS_ERROR);
            break;
        }

        auto drainCapture = [&]() {
            if (!mCaptureStreaming.load()) return;
            const uint32_t nPlanes = mCaptureNumPlanes.load();
            while (!mPollStop.load() && mCaptureStreaming.load()) {
                V4l2DqBufEvent ev {};
                if (!dequeueBuffer(V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, nPlanes, ev)) break;
                if (mCbs.onCaptureDq) mCbs.onCaptureDq(ev);
            }
        };
        auto drainOutput = [&]() {
            if (!mOutputStreaming.load()) return;
            while (!mPollStop.load() && mOutputStreaming.load()) {
                V4l2DqBufEvent ev {};
                if (!dequeueBuffer(V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, mOutputNumPlanes.load(), ev)) break;
                if (ev.flags & V4L2_BUF_FLAG_INPUT_UNSUPPORTED) {
                    OPENC2_ERROR("V4L2 OUTPUT buffer idx=%u flagged INPUT_UNSUPPORTED", ev.index);
                }
                if (mCbs.onOutputDq) mCbs.onOutputDq(ev);
            }
        };

        // 1. Dequeue finished CAPTURE buffers first (ensures trailing pre-reconfig frames
        //    are drained before PORT_SETTINGS_CHANGED is dispatched).
        if (pfds[0].revents & (POLLIN | POLLRDNORM)) {
            drainCapture();
        }

        // 2. Dequeue finished OUTPUT buffers
        if (pfds[0].revents & (POLLOUT | POLLWRNORM)) {
            drainOutput();
        }

        // 3. Dequeue V4L2 events (defer FLUSH_DONE until any remaining flushed buffers drain)
        uint32_t deferredFlushFlags = 0;
        if (pfds[0].revents & POLLPRI) {
            struct v4l2_event ev {};
            while (ops.ioctlFn(mFd, VIDIOC_DQEVENT, &ev) == 0) {
                if (
#ifndef OPENC2_MAINLINE
                    ev.type == V4L2_EVENT_MSM_VIDC_PORT_SETTINGS_CHANGED_INSUFFICIENT ||
                    ev.type == V4L2_EVENT_MSM_VIDC_PORT_SETTINGS_CHANGED_SUFFICIENT ||
#endif
                    ev.type == V4L2_EVENT_SOURCE_CHANGE) {
                    V4l2ReconfigEvent re {};
#ifndef OPENC2_MAINLINE
                    re.insufficient =
                        (ev.type != V4L2_EVENT_MSM_VIDC_PORT_SETTINGS_CHANGED_SUFFICIENT);
                    if (ev.type != V4L2_EVENT_SOURCE_CHANGE) {
                        const uint32_t* ptr = reinterpret_cast<const uint32_t*>(ev.u.data);
                        re.height = ptr[MSM_VIDC_HEIGHT];
                        re.width = ptr[MSM_VIDC_WIDTH];
                        re.bitDepth = ptr[MSM_VIDC_BIT_DEPTH];
                        re.picStruct = ptr[MSM_VIDC_PIC_STRUCT];
                        re.colorSpace = ptr[MSM_VIDC_COLOR_SPACE];
                        re.fwMinCount = ptr[MSM_VIDC_FW_MIN_COUNT];
                        re.cropLeft = ptr[MSM_VIDC_CROP_LEFT];
                        re.cropTop = ptr[MSM_VIDC_CROP_TOP];
                        re.cropWidth = ptr[MSM_VIDC_CROP_WIDTH];
                        re.cropHeight = ptr[MSM_VIDC_CROP_HEIGHT];
                    } else
#else
                    re.insufficient = true;
#endif
                    if (mBackend == V4l2BackendKind::MainlineVenus) {
                        // Mainline Venus V4L2_EVENT_SOURCE_CHANGE carries no inline metadata;
                        // query G_FMT, G_SELECTION(COMPOSE), and MIN_BUFFERS_FOR_CAPTURE.
                        struct v4l2_format capFmt {};
                        if (getFmt(V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, &capFmt)) {
                            re.width = capFmt.fmt.pix_mp.width;
                            re.height = capFmt.fmt.pix_mp.height;
                            const uint32_t pf = capFmt.fmt.pix_mp.pixelformat;
                            if (pf == V4L2_PIX_FMT_P010 || pf == V4L2_PIX_FMT_QC10C) {
                                re.bitDepth = MSM_VIDC_BIT_DEPTH_10;
                            }
                        }
                        uint32_t cl = 0, ct = 0, cw = 0, ch = 0;
                        if (getCrop(V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, &cl, &ct, &cw, &ch)) {
                            re.cropLeft = cl;
                            re.cropTop = ct;
                            re.cropWidth = cw;
                            re.cropHeight = ch;
                        }
                        int32_t minCap = 0;
                        if (getCtrl(V4L2_CID_MIN_BUFFERS_FOR_CAPTURE, &minCap) && minCap > 0) {
                            re.fwMinCount = static_cast<uint32_t>(minCap);
                        }
                    }
                    OPENC2_DEBUG("V4L2 PORT_SETTINGS_CHANGED(insuff=%d %ux%u bitDepth=%u picStruct=%u fwMin=%u)",
                          re.insufficient ? 1 : 0, re.width, re.height, re.bitDepth, re.picStruct, re.fwMinCount);
                    if (mCbs.onPortReconfig) mCbs.onPortReconfig(re);
                } else if (ev.type == V4L2_EVENT_EOS) {
                    OPENC2_DLOG(V4l2, "V4L2_EVENT_EOS received");
                    if (mCbs.onEosEvent) mCbs.onEosEvent();
#ifndef OPENC2_MAINLINE
                } else if (ev.type == V4L2_EVENT_MSM_VIDC_FLUSH_DONE) {
                    uint32_t flushFlags = *reinterpret_cast<const uint32_t*>(ev.u.data);
                    if (flushFlags == 0) {
                        flushFlags = V4L2_CMD_FLUSH_OUTPUT | V4L2_CMD_FLUSH_CAPTURE;
                    }
                    deferredFlushFlags |= flushFlags;
                } else if (ev.type == V4L2_EVENT_MSM_VIDC_RELEASE_BUFFER_REFERENCE) {
                    const uint32_t* ptr = reinterpret_cast<const uint32_t*>(ev.u.data);
                    if (mCbs.onReleaseBufferRef) {
                        mCbs.onReleaseBufferRef(static_cast<int>(ptr[0]), ptr[1]);
                    }
                } else if (ev.type == V4L2_EVENT_MSM_VIDC_RELEASE_UNQUEUED_BUFFER) {
                    const uint32_t* ptr = reinterpret_cast<const uint32_t*>(ev.u.data);
                    int64_t tsUs = static_cast<int64_t>(ptr[3]) * 1000000LL + ptr[4];
                    if (mCbs.onReleaseUnqueuedBuf) {
                        mCbs.onReleaseUnqueuedBuf(ptr[5], static_cast<int>(ptr[0]), tsUs);
                    }
                } else if (ev.type == V4L2_EVENT_MSM_VIDC_SYS_ERROR ||
                           ev.type == V4L2_EVENT_MSM_VIDC_HW_OVERLOAD ||
                           ev.type == V4L2_EVENT_MSM_VIDC_MAX_CLIENTS ||
                           ev.type == V4L2_EVENT_MSM_VIDC_HW_UNSUPPORTED) {
                    OPENC2_ERROR("V4L2 fatal hardware event: type=0x%x", ev.type);
                    if (mCbs.onFatalError) mCbs.onFatalError(ev.type);
#endif
                }
            }
        }

        // 4. If FLUSH_DONE arrived, drain any remaining flushed CAPTURE/OUTPUT buffers first
        if (deferredFlushFlags != 0) {
            drainCapture();
            drainOutput();
            if (mCbs.onFlushDone) {
                mCbs.onFlushDone(deferredFlushFlags);
            }
        } else if ((pfds[0].revents & POLLERR) &&
                   !(pfds[0].revents & (POLLIN | POLLRDNORM | POLLOUT | POLLWRNORM | POLLPRI)) &&
                   !(pfds[1].revents & (POLLIN | POLLERR))) {
            // vb2_poll() returns POLLERR when a streaming queue has 0 queued buffers;
            // yield briefly to avoid a 100% CPU busy-spin until buffers are queued or stopped.
            ::usleep(5000);
        }
    }
}

uint32_t V4l2Device::CodecTypeToV4l2PixFmt(CodecType type) {
    switch (type) {
        case CodecType::AVC:
            return V4L2_PIX_FMT_H264;
        case CodecType::HEVC:
        case CodecType::HEIC:
            return V4L2_PIX_FMT_HEVC;
        case CodecType::MPEG2:
            return V4L2_PIX_FMT_MPEG2;
        case CodecType::VP8:
            return V4L2_PIX_FMT_VP8;
        case CodecType::VP9:
            return V4L2_PIX_FMT_VP9;
    }
    return V4L2_PIX_FMT_H264;
}

uint32_t V4l2Device::V4l2PixFmtToHalPixFmt(uint32_t v4l2Fmt) {
    switch (v4l2Fmt) {
        case V4L2_PIX_FMT_NV21:
            return PixFmt::VENUS_NV21;
        case V4L2_PIX_FMT_UYVY:
            return PixFmt::HAL_UYVY;
        case V4L2_PIX_FMT_RGBA32:
            return PixFmt::HAL_RGBA_8888;
#ifndef OPENC2_MAINLINE
        case V4L2_PIX_FMT_RGBA8888_UBWC:
            return PixFmt::RGBA_UBWC;
        case V4L2_PIX_FMT_NV12_UBWC:
#endif
        case V4L2_PIX_FMT_QC08C:
#ifdef OPENC2_MAINLINE
            return PixFmt::HAL_YCBCR_420_888;
#else
            return PixFmt::VENUS_NV12_UBWC;
#endif
#ifndef OPENC2_MAINLINE
        case V4L2_PIX_FMT_NV12_TP10_UBWC:
#endif
        case V4L2_PIX_FMT_QC10C:
#ifdef OPENC2_MAINLINE
            return PixFmt::HAL_YCBCR_P010;
#else
            return PixFmt::VENUS_TP10_UBWC;
#endif
        case V4L2_PIX_FMT_P010:
#ifdef OPENC2_MAINLINE
            return PixFmt::HAL_YCBCR_P010;
#else
            return PixFmt::VENUS_P010;
#endif
#ifndef OPENC2_MAINLINE
        case V4L2_PIX_FMT_NV12_P010_UBWC:
        case V4L2_PIX_FMT_SDE_Y_CBCR_H2V2_P010_VENUS:
            return PixFmt::VENUS_P010;
        case V4L2_PIX_FMT_NV12_128:
        case V4L2_PIX_FMT_NV12_512:
#endif
        case V4L2_PIX_FMT_NV12:
#ifdef OPENC2_MAINLINE
            return PixFmt::HAL_YCBCR_420_888;
#else
            return PixFmt::VENUS_NV12;
#endif
        default:
#ifdef OPENC2_MAINLINE
            return PixFmt::HAL_YCBCR_420_888;
#else
            return PixFmt::VENUS_NV12_UBWC;
#endif
    }
}

uint32_t V4l2Device::HalPixFmtToV4l2PixFmt(int32_t halFmt, bool isUbwc) {
    const uint32_t uf = static_cast<uint32_t>(halFmt);
    if (uf == PixFmt::HAL_UYVY) return V4L2_PIX_FMT_UYVY;
    if (uf == PixFmt::HAL_YCRCB_420_SP || uf == PixFmt::VENUS_NV21) {
        return V4L2_PIX_FMT_NV21;
    }
    if (uf == PixFmt::HAL_YCBCR_P010) {
        return V4L2_PIX_FMT_P010;
    }
#ifdef OPENC2_MAINLINE
    (void)isUbwc;
    if (uf == PixFmt::HAL_RGBA_8888 || uf == PixFmt::HAL_RGBX_8888) {
        return V4L2_PIX_FMT_RGBA32;
    }
    return V4L2_PIX_FMT_NV12;
#else
    if (uf == PixFmt::RGBA_UBWC) return V4L2_PIX_FMT_RGBA8888_UBWC;
    if (uf == PixFmt::HAL_RGBA_8888 || uf == PixFmt::HAL_RGBX_8888) {
        return isUbwc ? V4L2_PIX_FMT_RGBA8888_UBWC : V4L2_PIX_FMT_RGBA32;
    }
    if (uf == PixFmt::NV12_LINEAR_FLEX) return V4L2_PIX_FMT_NV12_128;
    if (uf == PixFmt::NV12_UBWC_FLEX || uf == PixFmt::NV12_UBWC_FLEX_2 ||
        uf == PixFmt::NV12_UBWC_FLEX_4 || uf == PixFmt::NV12_UBWC_FLEX_8) {
        return V4L2_PIX_FMT_NV12_UBWC;
    }
    if (uf == PixFmt::VENUS_TP10_UBWC) return V4L2_PIX_FMT_NV12_TP10_UBWC;
    if (uf == PixFmt::VENUS_P010) {
        return isUbwc ? V4L2_PIX_FMT_NV12_P010_UBWC
                      : V4L2_PIX_FMT_SDE_Y_CBCR_H2V2_P010_VENUS;
    }
    if (uf == PixFmt::VENUS_NV12_UBWC) return V4L2_PIX_FMT_NV12_UBWC;
    if (uf == PixFmt::VENUS_NV12) return isUbwc ? V4L2_PIX_FMT_NV12_UBWC : V4L2_PIX_FMT_NV12;
    if (uf == PixFmt::VENUS_NV12_HEIF || uf == PixFmt::HAL_NV12_HEIF) {
        return V4L2_PIX_FMT_NV12_512;
    }
    if (uf == PixFmt::HAL_NV12_ENCODEABLE) return isUbwc ? V4L2_PIX_FMT_NV12_UBWC : V4L2_PIX_FMT_NV12;
    return isUbwc ? V4L2_PIX_FMT_NV12_UBWC : V4L2_PIX_FMT_NV12;
#endif
}

const char* V4l2Device::V4l2PixFmtName(uint32_t v4l2Fmt) {
    switch (v4l2Fmt) {
        case V4L2_PIX_FMT_H264:
            return "H264";
        case V4L2_PIX_FMT_HEVC:
            return "HEVC";
        case V4L2_PIX_FMT_VP8:
            return "VP8";
        case V4L2_PIX_FMT_VP9:
            return "VP9";
        case V4L2_PIX_FMT_MPEG2:
            return "MPEG2";
        case V4L2_PIX_FMT_NV12:
            return "NV12";
        case V4L2_PIX_FMT_NV21:
            return "NV21";
        case V4L2_PIX_FMT_P010:
            return "P010";
        case V4L2_PIX_FMT_QC08C:
            return "QC08C";
        case V4L2_PIX_FMT_QC10C:
            return "QC10C";
#ifndef OPENC2_MAINLINE
        case V4L2_PIX_FMT_NV12_128:
            return "NV12_128";
        case V4L2_PIX_FMT_NV12_512:
            return "NV12_512";
        case V4L2_PIX_FMT_NV12_UBWC:
            return "NV12_UBWC";
        case V4L2_PIX_FMT_NV12_TP10_UBWC:
            return "NV12_TP10_UBWC";
        case V4L2_PIX_FMT_NV12_P010_UBWC:
            return "NV12_P010_UBWC";
        case V4L2_PIX_FMT_SDE_Y_CBCR_H2V2_P010_VENUS:
            return "P010_VENUS";
        case V4L2_PIX_FMT_RGBA8888_UBWC:
            return "RGBA8888_UBWC";
#endif
        case V4L2_PIX_FMT_UYVY:
            return "UYVY";
        case V4L2_PIX_FMT_RGBA32:
            return "RGBA32";
        case V4L2_PIX_FMT_RGB32:
            return "RGB32";
        default:
            return "UNKNOWN";
    }
}

const char* V4l2Device::HalPixFmtName(uint32_t halFmt) {
    switch (halFmt) {
        case PixFmt::HAL_YV12:
            return "YV12";
        case PixFmt::HAL_YCBCR_420_SP:
            return "YCBCR_420_SP";
        case PixFmt::HAL_UYVY:
            return "UYVY";
        case PixFmt::VENUS_NV21:
            return "VENUS_NV21";
        case PixFmt::NV12_LINEAR_FLEX:
            return "NV12_LINEAR_FLEX";
        case PixFmt::NV12_UBWC_FLEX:
            return "NV12_UBWC_FLEX";
        case PixFmt::NV12_UBWC_FLEX_2:
            return "NV12_UBWC_FLEX_2";
        case PixFmt::NV12_UBWC_FLEX_4:
            return "NV12_UBWC_FLEX_4";
        case PixFmt::NV12_UBWC_FLEX_8:
            return "NV12_UBWC_FLEX_8";
        case PixFmt::RGBA_UBWC:
            return "RGBA_UBWC";
        case PixFmt::HAL_RGBA_8888:
            return "RGBA_8888";
        case PixFmt::HAL_RGBX_8888:
            return "RGBX_8888";
        case PixFmt::HAL_YCRCB_420_SP:
            return "YCrCb_420_SP";
        case PixFmt::HAL_YCBCR_420_888:
            return "YCbCr_420_888";
        case PixFmt::HAL_IMPL_DEFINED:
            return "IMPL_DEFINED";
        case PixFmt::VENUS_NV12:
            return "VENUS_NV12";
        case PixFmt::VENUS_NV12_UBWC:
            return "VENUS_NV12_UBWC";
        case PixFmt::VENUS_TP10_UBWC:
            return "VENUS_TP10_UBWC";
        case PixFmt::VENUS_P010:
            return "VENUS_P010";
        case PixFmt::VENUS_NV12_HEIF:
            return "VENUS_NV12_HEIF";
        case PixFmt::HAL_NV12_HEIF:
            return "HAL_NV12_HEIF";
        case PixFmt::HAL_NV12_ENCODEABLE:
            return "NV12_ENCODEABLE";
        default:
            return "UNKNOWN";
    }
}

void V4l2Device::ParseVenusExtradata(const void* data, size_t maxBytes, DecodedExtradata* out) {
#ifdef OPENC2_MAINLINE
    (void)data;
    (void)maxBytes;
    (void)out;
    return;
#else
    if (!data || !out || maxBytes < sizeof(struct msm_vidc_extradata_header)) {
        return;
    }
    const uint8_t* base = static_cast<const uint8_t*>(data);
    size_t offset = 0;

    while (offset + sizeof(struct msm_vidc_extradata_header) <= maxBytes) {
        const auto* hdr =
            reinterpret_cast<const struct msm_vidc_extradata_header*>(base + offset);
        if (hdr->type == MSM_VIDC_EXTRADATA_NONE || hdr->size == 0) {
            break;
        }
        if (hdr->size < sizeof(struct msm_vidc_extradata_header) ||
            hdr->size > maxBytes - offset) {
            break;
        }
        const size_t payloadAvail = hdr->size - offsetof(struct msm_vidc_extradata_header, data);
        const uint8_t* payload = reinterpret_cast<const uint8_t*>(hdr->data);

        switch (hdr->type) {
            case MSM_VIDC_EXTRADATA_OUTPUT_CROP: {
                if (payloadAvail >= sizeof(struct msm_vidc_output_crop_payload)) {
                    const auto* crop =
                        reinterpret_cast<const struct msm_vidc_output_crop_payload*>(payload);
                    if (crop->display_width > 0 && crop->display_height > 0) {
                        out->hasCrop = true;
                        out->cropLeft = crop->left;
                        out->cropTop = crop->top;
                        out->cropWidth = crop->display_width;
                        out->cropHeight = crop->display_height;
                    }
                    if (crop->misr_info[0].misr_set != 0) {
                        out->hasMisr = true;
                        std::memcpy(out->misrDpbLuma, crop->misr_info[0].misr_dpb_luma,
                                    sizeof(out->misrDpbLuma));
                        std::memcpy(out->misrOpbLuma, crop->misr_info[0].misr_opb_luma,
                                    sizeof(out->misrOpbLuma));
                    }
                }
                break;
            }
            case MSM_VIDC_EXTRADATA_INDEX: {
                if (payloadAvail >= sizeof(uint32_t)) {
                    uint32_t subType = 0;
                    std::memcpy(&subType, payload, sizeof(subType));
                    if (subType == MSM_VIDC_EXTRADATA_OUTPUT_CROP &&
                        payloadAvail >= sizeof(uint32_t) + sizeof(struct msm_vidc_output_crop_payload)) {
                        const auto* crop = reinterpret_cast<const struct msm_vidc_output_crop_payload*>(
                            payload + sizeof(uint32_t));
                        if (crop->display_width > 0 && crop->display_height > 0) {
                            out->hasCrop = true;
                            out->cropLeft = crop->left;
                            out->cropTop = crop->top;
                            out->cropWidth = crop->display_width;
                            out->cropHeight = crop->display_height;
                        }
                        if (crop->misr_info[0].misr_set != 0) {
                            out->hasMisr = true;
                            std::memcpy(out->misrDpbLuma, crop->misr_info[0].misr_dpb_luma,
                                        sizeof(out->misrDpbLuma));
                            std::memcpy(out->misrOpbLuma, crop->misr_info[0].misr_opb_luma,
                                        sizeof(out->misrOpbLuma));
                        }
                    } else if (subType == MSM_VIDC_EXTRADATA_ASPECT_RATIO &&
                               payloadAvail >= sizeof(uint32_t) + sizeof(struct msm_vidc_aspect_ratio_payload)) {
                        const auto* ar = reinterpret_cast<const struct msm_vidc_aspect_ratio_payload*>(
                            payload + sizeof(uint32_t));
                        if (ar->aspect_width > 0 && ar->aspect_height > 0) {
                            out->hasAspectRatio = true;
                            out->aspectWidth = ar->aspect_width;
                            out->aspectHeight = ar->aspect_height;
                        }
                    } else if (subType == MSM_VIDC_EXTRADATA_INPUT_CROP &&
                               payloadAvail >= sizeof(uint32_t) + sizeof(struct msm_vidc_input_crop_payload)) {
                        const auto* ic = reinterpret_cast<const struct msm_vidc_input_crop_payload*>(
                            payload + sizeof(uint32_t));
                        if (ic->width > 0 && ic->height > 0 && !out->hasCrop) {
                            out->hasCrop = true;
                            out->cropLeft = ic->left;
                            out->cropTop = ic->top;
                            out->cropWidth = ic->width;
                            out->cropHeight = ic->height;
                        }
                    }
                }
                break;
            }
            case MSM_VIDC_EXTRADATA_VUI_DISPLAY_INFO: {
                if (payloadAvail >= sizeof(struct msm_vidc_vui_display_info_payload)) {
                    const auto* vui =
                        reinterpret_cast<const struct msm_vidc_vui_display_info_payload*>(payload);
                    if (vui->video_signal_present_flag) {
                        out->hasColorAspects = true;
                        out->colorAspects.range = vui->video_full_range_flag
                                                      ? C2Color::RANGE_FULL
                                                      : C2Color::RANGE_LIMITED;
                        if (vui->color_description_present_flag) {
                            out->colorAspects.primaries = OpenC2ColorUtils::IsoPrimariesToC2(vui->color_primaries);
                            out->colorAspects.transfer = OpenC2ColorUtils::IsoTransferToC2(vui->transfer_char);
                            out->colorAspects.matrix = OpenC2ColorUtils::IsoMatrixToC2(vui->matrix_coeffs);
                        }
                    }
                }
                break;
            }
            case MSM_VIDC_EXTRADATA_VPX_COLORSPACE_INFO: {
                if (payloadAvail >= sizeof(struct msm_vidc_vpx_colorspace_payload)) {
                    const auto* vpx =
                        reinterpret_cast<const struct msm_vidc_vpx_colorspace_payload*>(payload);
                    out->hasColorAspects = true;
                    // VP9 bitstream headers do NOT signal transfer characteristics (PQ ST.2084 /
                    // HLG come from the WebM/MP4 container via default.color.transfer). Keep
                    // transfer = TRANSFER_UNSPECIFIED so container HDR transfer is preserved.
                    out->colorAspects.transfer = C2Color::TRANSFER_UNSPECIFIED;
                    out->colorAspects.range =
                        vpx->yuv_range_flag ? C2Color::RANGE_FULL : C2Color::RANGE_LIMITED;
                    switch (vpx->color_space) {
                        case MSM_VIDC_CS_BT_601:
                        case MSM_VIDC_CS_SMPTE_170:
                            out->colorAspects.primaries = C2Color::PRIMARIES_BT601_525;
                            out->colorAspects.matrix = C2Color::MATRIX_BT601;
                            break;
                        case MSM_VIDC_CS_BT_709:
                            out->colorAspects.primaries = C2Color::PRIMARIES_BT709;
                            out->colorAspects.matrix = C2Color::MATRIX_BT709;
                            break;
                        case MSM_VIDC_CS_BT_2020:
                            out->colorAspects.primaries = C2Color::PRIMARIES_BT2020;
                            out->colorAspects.matrix = C2Color::MATRIX_BT2020;
                            break;
                        default:
                            break;
                    }
                }
                break;
            }
            case MSM_VIDC_EXTRADATA_MPEG2_SEQDISP: {
                if (payloadAvail >= sizeof(struct msm_vidc_mpeg2_seqdisp_payload)) {
                    const auto* mp2 =
                        reinterpret_cast<const struct msm_vidc_mpeg2_seqdisp_payload*>(payload);
                    if (mp2->color_descp) {
                        out->hasColorAspects = true;
                        out->colorAspects.primaries = OpenC2ColorUtils::IsoPrimariesToC2(mp2->color_primaries);
                        out->colorAspects.transfer = OpenC2ColorUtils::IsoTransferToC2(mp2->transfer_char);
                        out->colorAspects.matrix = OpenC2ColorUtils::IsoMatrixToC2(mp2->matrix_coeffs);
                    }
                }
                break;
            }
            case MSM_VIDC_EXTRADATA_MASTERING_DISPLAY_COLOUR_SEI: {
                if (payloadAvail >= sizeof(struct msm_vidc_mastering_display_colour_sei_payload)) {
                    const auto* md = reinterpret_cast<
                        const struct msm_vidc_mastering_display_colour_sei_payload*>(payload);
                    const bool nonZero =
                        md->nDisplayPrimariesX[0] || md->nDisplayPrimariesY[0] ||
                        md->nDisplayPrimariesX[1] || md->nDisplayPrimariesY[1] ||
                        md->nDisplayPrimariesX[2] || md->nDisplayPrimariesY[2] ||
                        md->nWhitePointX || md->nWhitePointY ||
                        md->nMaxDisplayMasteringLuminance || md->nMinDisplayMasteringLuminance;
                    if (nonZero) {
                        out->hasHdrStatic = true;
                        // SEI uses G, B, R order in 0.00002 units; C2 uses float [0..1]
                        out->hdrStatic.mastering.green.x = md->nDisplayPrimariesX[0] / 50000.0f;
                        out->hdrStatic.mastering.green.y = md->nDisplayPrimariesY[0] / 50000.0f;
                        out->hdrStatic.mastering.blue.x = md->nDisplayPrimariesX[1] / 50000.0f;
                        out->hdrStatic.mastering.blue.y = md->nDisplayPrimariesY[1] / 50000.0f;
                        out->hdrStatic.mastering.red.x = md->nDisplayPrimariesX[2] / 50000.0f;
                        out->hdrStatic.mastering.red.y = md->nDisplayPrimariesY[2] / 50000.0f;
                        out->hdrStatic.mastering.white.x = md->nWhitePointX / 50000.0f;
                        out->hdrStatic.mastering.white.y = md->nWhitePointY / 50000.0f;
                        float maxLum = md->nMaxDisplayMasteringLuminance / 10000.0f;
                        if (md->nMaxDisplayMasteringLuminance != 0 && maxLum < 100.0f) {
                            maxLum = 1000.0f;
                        }
                        out->hdrStatic.mastering.maxLuminance = maxLum;
                        out->hdrStatic.mastering.minLuminance =
                            md->nMinDisplayMasteringLuminance / 10000.0f;
                    }
                }
                break;
            }
            case MSM_VIDC_EXTRADATA_CONTENT_LIGHT_LEVEL_SEI: {
                if (payloadAvail >= sizeof(struct msm_vidc_content_light_level_sei_payload)) {
                    const auto* cll = reinterpret_cast<
                        const struct msm_vidc_content_light_level_sei_payload*>(payload);
                    if (cll->nMaxContentLight != 0 || cll->nMaxPicAverageLight != 0) {
                        out->hasHdrStatic = true;
                        out->hdrStatic.maxCll = static_cast<float>(cll->nMaxContentLight);
                        out->hdrStatic.maxFall = static_cast<float>(cll->nMaxPicAverageLight);
                    }
                }
                break;
            }
            case MSM_VIDC_EXTRADATA_INTERLACE_VIDEO: {
                if (payloadAvail >= sizeof(struct msm_vidc_interlace_payload)) {
                    const auto* interlace =
                        reinterpret_cast<const struct msm_vidc_interlace_payload*>(payload);
                    // Mask out MBAFF flag bit (0x20) before checking progressive vs interlaced
                    const uint32_t scanFmt = interlace->format & ~0x20u;
                    out->isInterlaced = (scanFmt != MSM_VIDC_INTERLACE_FRAME_PROGRESSIVE);
                }
                break;
            }
            case MSM_VIDC_EXTRADATA_RECOVERY_POINT_SEI: {
                if (payloadAvail >= sizeof(struct msm_vidc_recoverysei_payload)) {
                    const auto* rec =
                        reinterpret_cast<const struct msm_vidc_recoverysei_payload*>(payload);
                    if (rec->flags != MSM_VIDC_FRAME_RECONSTRUCTION_CORRECT) {
                        out->dataCorrupt = true;
                    }
                }
                break;
            }
            case MSM_VIDC_EXTRADATA_TIMESTAMP: {
                if (payloadAvail >= sizeof(struct msm_vidc_ts_payload)) {
                    const auto* ts = reinterpret_cast<const struct msm_vidc_ts_payload*>(payload);
                    out->hasTimestamp = true;
                    out->timestampUs = static_cast<int64_t>(
                        static_cast<uint64_t>(ts->timestamp_lo) |
                        (static_cast<uint64_t>(ts->timestamp_hi) << 32));
                }
                break;
            }
            case MSM_VIDC_EXTRADATA_STREAM_USERDATA: {
                // Dynamic HDR10+ SEI userdata carries a 4-byte type header followed by
                // ITU-T T.35 SMPTE ST 2094-40 payload (0xB5 0x00 0x3C 0x00 0x01 ...).
                if (payloadAvail > sizeof(uint32_t) && !out->hasHdr10Plus) {
                    const size_t copyLen = std::min<size_t>(payloadAvail - sizeof(uint32_t), 1024u);
                    const uint8_t* p = payload + sizeof(uint32_t);
                    if (copyLen >= 5u &&
                        p[0] == 0xB5 && p[1] == 0x00 && p[2] == 0x3C &&
                        p[3] == 0x00 && p[4] == 0x01) {
                        out->hasHdr10Plus = true;
                        out->hdr10Plus.assign(p, p + copyLen);
                    }
                }
                break;
            }
            case MSM_VIDC_EXTRADATA_HDR10PLUS_METADATA: {
                if (payloadAvail >= sizeof(uint32_t)) {
                    const auto* h10p =
                        reinterpret_cast<const struct msm_vidc_hdr10plus_metadata_payload*>(payload);
                    size_t availData = payloadAvail - offsetof(struct msm_vidc_hdr10plus_metadata_payload, data);
                    size_t copyLen = std::min<size_t>(h10p->size, std::min<size_t>(availData, 1024u));
                    if (copyLen > 0) {
                        out->hasHdr10Plus = true;
                        const uint8_t* p = reinterpret_cast<const uint8_t*>(h10p->data);
                        out->hdr10Plus.assign(p, p + copyLen);
                    }
                }
                break;
            }
            case MSM_VIDC_EXTRADATA_FRAME_QP: {
                if (payloadAvail >= sizeof(struct msm_vidc_frame_qp_payload)) {
                    const auto* qp = reinterpret_cast<const struct msm_vidc_frame_qp_payload*>(payload);
                    out->hasFrameQp = true;
                    out->frameQp = qp->frame_qp;
                }
                break;
            }
            case MSM_VIDC_EXTRADATA_FRAME_RATE: {
                if (payloadAvail >= sizeof(struct msm_vidc_framerate_payload)) {
                    const auto* fr = reinterpret_cast<const struct msm_vidc_framerate_payload*>(payload);
                    if (fr->frame_rate > 0) {
                        out->hasFrameRate = true;
                        out->frameRateQ16 = fr->frame_rate;
                    }
                }
                break;
            }
            case MSM_VIDC_EXTRADATA_NUM_CONCEALED_MB: {
                if (payloadAvail >= sizeof(uint32_t)) {
                    uint32_t concealed = 0;
                    std::memcpy(&concealed, payload, sizeof(concealed));
                    out->concealedMbs = concealed;
                    if (concealed) out->dataCorrupt = true;
                }
                break;
            }
            case MSM_VIDC_EXTRADATA_FRAME_BITS_INFO: {
                if (payloadAvail >= sizeof(struct msm_vidc_frame_bits_info_payload)) {
                    const auto* fbi =
                        reinterpret_cast<const struct msm_vidc_frame_bits_info_payload*>(payload);
                    out->frameBits = fbi->frame_bits;
                    out->headerBits = fbi->header_bits;
                }
                break;
            }
            case MSM_VIDC_EXTRADATA_S3D_FRAME_PACKING: {
                if (payloadAvail >= sizeof(struct msm_vidc_s3d_frame_packing_payload)) {
                    const auto* s3d =
                        reinterpret_cast<const struct msm_vidc_s3d_frame_packing_payload*>(payload);
                    out->isS3d = (s3d->cancel_flag == 0);
                }
                break;
            }
            case MSM_VIDC_EXTRADATA_PANSCAN_WINDOW: {
                if (payloadAvail >= sizeof(struct msm_vidc_panscan_window_payload)) {
                    const auto* ps =
                        reinterpret_cast<const struct msm_vidc_panscan_window_payload*>(payload);
                    if (ps->num_panscan_windows > 0) {
                        out->hasPanScan = true;
                        out->panScanLeft = ps->wnd[0].panscan_width_offset;
                        out->panScanTop = ps->wnd[0].panscan_height_offset;
                        out->panScanWidth = ps->wnd[0].panscan_window_width;
                        out->panScanHeight = ps->wnd[0].panscan_window_height;
                    }
                }
                break;
            }
            case MSM_VIDC_EXTRADATA_ASPECT_RATIO: {
                if (payloadAvail >= sizeof(struct msm_vidc_aspect_ratio_payload)) {
                    const auto* ar =
                        reinterpret_cast<const struct msm_vidc_aspect_ratio_payload*>(payload);
                    if (ar->aspect_width > 0 && ar->aspect_height > 0) {
                        out->hasAspectRatio = true;
                        out->aspectWidth = ar->aspect_width;
                        out->aspectHeight = ar->aspect_height;
                    }
                }
                break;
            }
            case MSM_VIDC_EXTRADATA_METADATA_LTRINFO: {
                if (payloadAvail >= sizeof(uint32_t)) {
                    uint32_t ltr = 0;
                    std::memcpy(&ltr, payload, sizeof(ltr));
                    out->hasLtrInfo = true;
                    out->ltrIndex = ltr;
                }
                break;
            }
            case MSM_VIDC_EXTRADATA_HDR_HIST: {
                const size_t binCount = std::min<size_t>(payloadAvail / sizeof(uint32_t), 1024u);
                if (binCount > 0) {
                    out->hasHdrHistogram = true;
                    out->hdrHistogram.resize(binCount);
                    std::memcpy(out->hdrHistogram.data(), payload, binCount * sizeof(uint32_t));
                }
                break;
            }
            default:
                break;
        }

        offset += hdr->size;
    }
#endif  // !OPENC2_MAINLINE
}

size_t V4l2Device::BuildEncoderInputExtradata(const EncoderInputExtradata& in,
                                              void* dstBuf, size_t dstCap) {
#ifdef OPENC2_MAINLINE
    (void)in;
    (void)dstBuf;
    (void)dstCap;
    return 0;
#else
    if (!dstBuf || dstCap < sizeof(struct msm_vidc_extradata_header)) return 0;
    auto* dst = static_cast<uint8_t*>(dstBuf);
    size_t off = 0;
    constexpr size_t kHdrPrefix = offsetof(struct msm_vidc_extradata_header, data);
    constexpr size_t kTermSize = sizeof(struct msm_vidc_extradata_header);

    auto align4 = [](size_t n) -> size_t { return (n + 3u) & ~size_t{3u}; };

    if (in.hasRoi) {
        const size_t mapLen = in.roiQpMap.size();
        const size_t payloadBytes =
            align4(offsetof(struct msm_vidc_roi_qp_payload, data) + mapLen);
        const size_t totalEntry = align4(kHdrPrefix + payloadBytes);
        if (off + totalEntry + kTermSize <= dstCap) {
            auto* hdr = reinterpret_cast<struct msm_vidc_extradata_header*>(dst + off);
            std::memset(hdr, 0, totalEntry);
            hdr->size = static_cast<uint32_t>(totalEntry);
            hdr->version = 1;
            hdr->type = MSM_VIDC_EXTRADATA_ROI_QP;
            hdr->data_size = static_cast<uint32_t>(payloadBytes);
            auto* roi = reinterpret_cast<struct msm_vidc_roi_qp_payload*>(hdr->data);
            roi->upper_qp_offset = in.roiUpperQpOffset;
            roi->lower_qp_offset = in.roiLowerQpOffset;
            roi->b_roi_info = 1;
            roi->mbi_info_size = static_cast<uint32_t>(mapLen);
            if (mapLen > 0) {
                std::memcpy(roi->data, in.roiQpMap.data(), mapLen);
            }
            off += totalEntry;
        }
    }

    if (in.hasHdr10Plus && !in.hdr10Plus.empty()) {
        const size_t dataLen = std::min<size_t>(in.hdr10Plus.size(), 1024u);
        const size_t payloadBytes =
            align4(offsetof(struct msm_vidc_hdr10plus_metadata_payload, data) + dataLen);
        const size_t totalEntry = align4(kHdrPrefix + payloadBytes);
        if (off + totalEntry + kTermSize <= dstCap) {
            auto* hdr = reinterpret_cast<struct msm_vidc_extradata_header*>(dst + off);
            std::memset(hdr, 0, totalEntry);
            hdr->size = static_cast<uint32_t>(totalEntry);
            hdr->version = 1;
            hdr->type = MSM_VIDC_EXTRADATA_HDR10PLUS_METADATA;
            hdr->data_size = static_cast<uint32_t>(payloadBytes);
            auto* h10p = reinterpret_cast<struct msm_vidc_hdr10plus_metadata_payload*>(hdr->data);
            h10p->size = static_cast<uint32_t>(dataLen);
            std::memcpy(h10p->data, in.hdr10Plus.data(), dataLen);
            off += totalEntry;
        }
    }

    if (in.hasCvp && !in.cvpPayload.empty()) {
        constexpr size_t kCvpBytes = sizeof(struct msm_vidc_enc_cvp_metadata_payload);
        const size_t totalEntry = align4(kHdrPrefix + kCvpBytes);
        if (off + totalEntry + kTermSize <= dstCap) {
            auto* hdr = reinterpret_cast<struct msm_vidc_extradata_header*>(dst + off);
            std::memset(hdr, 0, totalEntry);
            hdr->size = static_cast<uint32_t>(totalEntry);
            hdr->version = 1;
            hdr->type = MSM_VIDC_EXTRADATA_CVP_METADATA;
            hdr->data_size = static_cast<uint32_t>(kCvpBytes);
            const size_t copyLen = std::min<size_t>(in.cvpPayload.size(), kCvpBytes);
            std::memcpy(hdr->data, in.cvpPayload.data(), copyLen);
            off += totalEntry;
        }
    }

    auto* term = reinterpret_cast<struct msm_vidc_extradata_header*>(dst + off);
    std::memset(term, 0, kTermSize);
    term->size = static_cast<uint32_t>(kTermSize);
    term->type = MSM_VIDC_EXTRADATA_NONE;
    off += kTermSize;
    return off;
#endif  // !OPENC2_MAINLINE
}

}  // namespace openc2
