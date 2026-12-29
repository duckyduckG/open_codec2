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
#include "OpenC2Interface.h"

namespace openc2 {

V4l2Device::~V4l2Device() {
    close();
}

bool V4l2Device::open(C2Component::kind_t kind) {
    const bool isDecoder = kind == C2Component::KIND_DECODER;
    const bool isEncoder = kind == C2Component::KIND_ENCODER;
    if (!isDecoder && !isEncoder) return false;

    close();
    mKind = kind;
    const char* devPath = isDecoder ? "/dev/video32" : "/dev/video33";
    mFd = ::open(devPath, O_RDWR | O_NONBLOCK);
    if (mFd < 0) {
        OPENC2_ERROR("open(%s) failed: %s", devPath, std::strerror(errno));
        return false;
    }

    struct v4l2_capability cap {};
    if (::ioctl(mFd, VIDIOC_QUERYCAP, &cap) != 0) {
        OPENC2_ERROR("VIDIOC_QUERYCAP(%s) failed: %s", devPath, std::strerror(errno));
        close();
        return false;
    }
    // msm_vidc queues an EOS marker on STOP and keeps both queues streaming.
    // Its command handler has no START operation.
    mStopQueuesEos = std::strcmp(reinterpret_cast<const char*>(cap.driver), "msm_vidc_driver") == 0;
    OPENC2_DEBUG("Opened %s (driver=%s card=%s caps=0x%x)",
          devPath, cap.driver, cap.card, cap.capabilities);

    if (!subscribeEvents()) {
        OPENC2_WARN("Some V4L2 events could not be subscribed on %s", devPath);
    }

    mWakeupFd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (mWakeupFd < 0) {
        OPENC2_ERROR("eventfd failed: %s", std::strerror(errno));
        close();
        return false;
    }
    return true;
}

void V4l2Device::close() {
    stopPollThread();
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
        ::ioctl(mFd, VIDIOC_UNSUBSCRIBE_EVENT, &sub);
        ::close(mFd);
        mFd = -1;
    }
    if (mWakeupFd >= 0) {
        ::close(mWakeupFd);
        mWakeupFd = -1;
    }
    mOutputStreaming.store(false);
    mCaptureStreaming.store(false);
    mOutputNumPlanes.store(1);
    mCaptureNumPlanes.store(1);
}

bool V4l2Device::subscribeEvents() {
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
        if (::ioctl(mFd, VIDIOC_SUBSCRIBE_EVENT, &sub) != 0) {
            allOk = false;
        }
    }
    return allOk;
}

bool V4l2Device::setCtrl(uint32_t id, int32_t value) {
    if (mFd < 0) return false;
    struct v4l2_control ctrl {};
    ctrl.id = id;
    ctrl.value = value;
    if (::ioctl(mFd, VIDIOC_S_CTRL, &ctrl) == 0) return true;

    // Retry once before the frame is queued. Leave unsupported controls alone.
    if ((id == V4L2_CID_MPEG_VIDEO_BITRATE || id == V4L2_CID_MPEG_VIDEO_BITRATE_MODE ||
         id == V4L2_CID_MPEG_VIDC_COMPRESSION_QUALITY || id == V4L2_CID_MPEG_VIDEO_FORCE_KEY_FRAME) &&
        (errno == EINTR || errno == EAGAIN || errno == EBUSY || errno == EIO)) {
        OPENC2_DEBUG("Retry VIDIOC_S_CTRL id=0x%x errno=%d", id, errno);
        ctrl.value = value;
        if (::ioctl(mFd, VIDIOC_S_CTRL, &ctrl) == 0) return true;
    }
    OPENC2_WARN("VIDIOC_S_CTRL(id=0x%x, val=%d) failed: %s", id, value, std::strerror(errno));
    return false;
}

bool V4l2Device::setIntraRefreshPeriod(int32_t frames, bool preferCyclic) {
    if (mFd < 0 || frames <= 0) return false;

    // Old VIDC logs an error for every missing QUERYCTRL. S_CTRL rejects
    // unsupported types without that noise and returns the selected value.
    const auto selectType = [this](int32_t type) {
        struct v4l2_control ctrl {};
        ctrl.id = V4L2_CID_MPEG_VIDEO_VIDC_INTRA_REFRESH_TYPE;
        ctrl.value = type;
        return ::ioctl(mFd, VIDIOC_S_CTRL, &ctrl) == 0 && ctrl.value == type;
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
}

bool V4l2Device::getCtrl(uint32_t id, int32_t* outValue) {
    if (mFd < 0 || !outValue) return false;
    struct v4l2_control ctrl {};
    ctrl.id = id;
    if (::ioctl(mFd, VIDIOC_G_CTRL, &ctrl) != 0) {
        return false;
    }
    *outValue = ctrl.value;
    return true;
}

bool V4l2Device::queryCtrl(uint32_t id, struct v4l2_queryctrl* outQc) {
    if (mFd < 0 || !outQc) return false;
    std::memset(outQc, 0, sizeof(*outQc));
    outQc->id = id;
    return ::ioctl(mFd, VIDIOC_QUERYCTRL, outQc) == 0;
}

bool V4l2Device::setFmt(enum v4l2_buf_type type, uint32_t width, uint32_t height,
                        uint32_t pixelformat, struct v4l2_format* outFmt) {
    if (mFd < 0) return false;
    struct v4l2_format fmt {};
    fmt.type = type;
    fmt.fmt.pix_mp.width = width;
    fmt.fmt.pix_mp.height = height;
    fmt.fmt.pix_mp.pixelformat = pixelformat;
    fmt.fmt.pix_mp.field = V4L2_FIELD_NONE;
    if (::ioctl(mFd, VIDIOC_S_FMT, &fmt) != 0) {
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
    if (::ioctl(mFd, VIDIOC_G_FMT, &fmt) != 0) {
        OPENC2_ERROR("VIDIOC_G_FMT(type=%d) failed: %s", static_cast<int>(type), std::strerror(errno));
        return false;
    }
    *outFmt = fmt;
    return true;
}

bool V4l2Device::getCrop(enum v4l2_buf_type type, uint32_t* left, uint32_t* top,
                         uint32_t* width, uint32_t* height) {
    if (mFd < 0) return false;
    struct v4l2_selection sel {};
    sel.type = type;
    sel.target = V4L2_SEL_TGT_COMPOSE;
    if (::ioctl(mFd, VIDIOC_G_SELECTION, &sel) == 0 && sel.r.width > 0 && sel.r.height > 0) {
        if (left) *left = static_cast<uint32_t>(std::max<int32_t>(0, sel.r.left));
        if (top) *top = static_cast<uint32_t>(std::max<int32_t>(0, sel.r.top));
        if (width) *width = sel.r.width;
        if (height) *height = sel.r.height;
        return true;
    }
    struct v4l2_crop crop {};
    crop.type = type;
    if (::ioctl(mFd, VIDIOC_G_CROP, &crop) == 0 && crop.c.width > 0 && crop.c.height > 0) {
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
    struct v4l2_selection sel {};
    sel.type = type;
    sel.target = V4L2_SEL_TGT_CROP;
    sel.r.left = static_cast<int32_t>(left);
    sel.r.top = static_cast<int32_t>(top);
    sel.r.width = width;
    sel.r.height = height;
    if (::ioctl(mFd, VIDIOC_S_SELECTION, &sel) == 0) {
        return true;
    }
    struct v4l2_crop crop {};
    crop.type = type;
    crop.c = sel.r;
    return ::ioctl(mFd, VIDIOC_S_CROP, &crop) == 0;
}

bool V4l2Device::setEncHdrStaticInfo(const C2HdrStaticMetadataStruct& hdr) {
    if (mFd < 0) return false;
    const auto& m = hdr.mastering;
    if (m.maxLuminance <= 0.0f && hdr.maxCll <= 0.0f && hdr.maxFall <= 0.0f) {
        return true;
    }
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
        static_cast<uint32_t>(std::lround(m.green.x * 50000.0f)),
        static_cast<uint32_t>(std::lround(m.green.y * 50000.0f)),
        static_cast<uint32_t>(std::lround(m.blue.x * 50000.0f)),
        static_cast<uint32_t>(std::lround(m.blue.y * 50000.0f)),
        static_cast<uint32_t>(std::lround(m.red.x * 50000.0f)),
        static_cast<uint32_t>(std::lround(m.red.y * 50000.0f)),
        static_cast<uint32_t>(std::lround(m.white.x * 50000.0f)),
        static_cast<uint32_t>(std::lround(m.white.y * 50000.0f)),
        static_cast<uint32_t>(std::lround(m.maxLuminance * 10000.0f)),
        static_cast<uint32_t>(std::lround(m.minLuminance * 10000.0f)),
        static_cast<uint32_t>(std::lround(hdr.maxCll)),
        static_cast<uint32_t>(std::lround(hdr.maxFall)),
    };
    bool ok = true;
    for (int i = 0; i < 12; ++i) {
        int32_t packed = static_cast<int32_t>((vals[i] & 0x0FFFFFFFu) | (types[i] << 28));
        if (!setCtrl(V4L2_CID_MPEG_VIDC_VENC_HDR_INFO, packed)) {
            ok = false;
        }
    }
    return ok;
}

bool V4l2Device::setEncSarInfo(uint32_t sarWidth, uint32_t sarHeight) {
    if (mFd < 0 || sarWidth == 0 || sarHeight == 0) return false;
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
    return ::ioctl(mFd, VIDIOC_S_EXT_CTRLS, &ext) == 0;
}

bool V4l2Device::setFrameRate(float fps) {
    if (mFd < 0 || !std::isfinite(fps) || fps <= 0.0f) return false;
    fps = std::min(fps, 10000.0f);
    const int32_t q16 = static_cast<int32_t>(fps * 65536.0f);
    if (q16 == 0) return false;
    if (setCtrl(V4L2_CID_MPEG_VIDC_VIDEO_FRAME_RATE, q16)) return true;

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
    return ::ioctl(mFd, VIDIOC_S_PARM, &sp) == 0;
}

bool V4l2Device::setOperatingRate(float fps) {
    if (std::isnan(fps) || fps <= 0.0f) return false;
    constexpr auto kTurbo = std::numeric_limits<int32_t>::max();
    const double encoded = static_cast<double>(fps) * 65536.0;
    const int32_t rate = encoded >= kTurbo ? kTurbo : static_cast<int32_t>(encoded);
    return rate > 0 && setCtrl(V4L2_CID_MPEG_VIDC_VIDEO_OPERATING_RATE, rate);
}

bool V4l2Device::reqBufs(enum v4l2_buf_type type, uint32_t count, uint32_t* actualCount) {
    if (mFd < 0) return false;
    struct v4l2_requestbuffers req {};
    req.count = count;
    req.type = type;
    req.memory = V4L2_MEMORY_DMABUF;
    if (::ioctl(mFd, VIDIOC_REQBUFS, &req) != 0) {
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
    const uint32_t numPlanes = (extraFd >= 0 && extraAllocLen > 0) ? 2u : 1u;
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
    planes[0].reserved[MSM_VIDC_INPUT_TAG_1] = tag1;

    if (numPlanes == 2u) {
        planes[1].m.fd = extraFd;
        planes[1].data_offset = 0;
        planes[1].bytesused = std::min(extraPayloadLen, extraAllocLen);
        planes[1].length = extraAllocLen;
    }

    if (::ioctl(mFd, VIDIOC_QBUF, &buf) != 0) {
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
    const uint32_t numPlanes = (extraFd >= 0 && extraLen > 0 && mCaptureNumPlanes.load() >= 2) ? 2u : 1u;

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

    if (::ioctl(mFd, VIDIOC_QBUF, &buf) != 0) {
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
    if (::ioctl(mFd, VIDIOC_STREAMON, &t) != 0) {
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
    if (::ioctl(mFd, VIDIOC_STREAMOFF, &t) != 0) {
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
    if (mKind == C2Component::KIND_DECODER) {
        struct v4l2_decoder_cmd cmd {};
        cmd.cmd = V4L2_CMD_FLUSH;
        cmd.flags = flushFlags;
        if (::ioctl(mFd, VIDIOC_DECODER_CMD, &cmd) != 0) {
            OPENC2_WARN("VIDIOC_DECODER_CMD(FLUSH 0x%x) failed: %s", flushFlags, std::strerror(errno));
            return false;
        }
    } else if (mKind == C2Component::KIND_ENCODER) {
        struct v4l2_encoder_cmd cmd {};
        cmd.cmd = V4L2_CMD_FLUSH;
        cmd.flags = flushFlags;
        if (::ioctl(mFd, VIDIOC_ENCODER_CMD, &cmd) != 0) {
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
    if (mKind == C2Component::KIND_DECODER) {
        struct v4l2_decoder_cmd cmd {};
        cmd.cmd = V4L2_DEC_CMD_STOP;
        if (::ioctl(mFd, VIDIOC_DECODER_CMD, &cmd) != 0) {
            OPENC2_ERROR("VIDIOC_DECODER_CMD(STOP) failed: %s", std::strerror(errno));
            return false;
        }
    } else if (mKind == C2Component::KIND_ENCODER) {
        struct v4l2_encoder_cmd cmd {};
        cmd.cmd = V4L2_ENC_CMD_STOP;
        if (::ioctl(mFd, VIDIOC_ENCODER_CMD, &cmd) != 0) {
            OPENC2_ERROR("VIDIOC_ENCODER_CMD(STOP) failed: %s", std::strerror(errno));
            return false;
        }
    }
    return true;
}

bool V4l2Device::sendStartCmd() {
    if (mFd < 0) return false;
    if (mStopQueuesEos) return true;
    if (mKind == C2Component::KIND_DECODER) {
        struct v4l2_decoder_cmd cmd {};
        cmd.cmd = V4L2_DEC_CMD_START;
        if (::ioctl(mFd, VIDIOC_DECODER_CMD, &cmd) != 0) {
            OPENC2_DEBUG("VIDIOC_DECODER_CMD(START) returned: %s", std::strerror(errno));
            return false;
        }
    } else if (mKind == C2Component::KIND_ENCODER) {
        struct v4l2_encoder_cmd cmd {};
        cmd.cmd = V4L2_ENC_CMD_START;
        if (::ioctl(mFd, VIDIOC_ENCODER_CMD, &cmd) != 0) {
            OPENC2_DEBUG("VIDIOC_ENCODER_CMD(START) returned: %s", std::strerror(errno));
            return false;
        }
    }
    return true;
}

void V4l2Device::setCaptureNumPlanes(uint32_t numPlanes) {
    mCaptureNumPlanes.store(std::max<uint32_t>(1u, std::min<uint32_t>(2u, numPlanes)));
}

bool V4l2Device::startPollThread(V4l2PollCallbacks cbs, uint32_t captureNumPlanes) {
    stopPollThread();
    if (mFd < 0 || mWakeupFd < 0) return false;
    mCbs = std::move(cbs);
    setCaptureNumPlanes(captureNumPlanes);
    mPollStop.store(false);
    // Drain any stale wakeup count
    uint64_t val = 0;
    while (::read(mWakeupFd, &val, sizeof(val)) > 0) {}
    mPollThread = std::thread(&V4l2Device::pollLoop, this);
    return true;
}

void V4l2Device::stopPollThread() {
    mPollStop.store(true);
    if (mWakeupFd >= 0) {
        uint64_t one = 1;
        ssize_t unused = ::write(mWakeupFd, &one, sizeof(one));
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
    if (::ioctl(mFd, VIDIOC_DQBUF, &buf) != 0) return false;

    ev.index = buf.index;
    ev.flags = buf.flags;
    ev.timestampUs = static_cast<int64_t>(buf.timestamp.tv_sec) * 1000000LL +
                     static_cast<int64_t>(buf.timestamp.tv_usec);
    ev.numPlanes = std::min<uint32_t>(2u, buf.length);
    for (uint32_t p = 0; p < ev.numPlanes; ++p) {
        ev.planes[p].bytesused = planes[p].bytesused;
        ev.planes[p].length = planes[p].length;
        ev.planes[p].dataOffset = planes[p].data_offset;
        ev.planes[p].fd = planes[p].m.fd;
        ev.planes[p].tag1 = planes[p].reserved[MSM_VIDC_INPUT_TAG_1];
        ev.planes[p].tag2 = planes[p].reserved[MSM_VIDC_INPUT_TAG_1 + 1];
    }
    return true;
}

void V4l2Device::pollLoop() {
    ::prctl(PR_SET_NAME, reinterpret_cast<unsigned long>(
        mKind == C2Component::KIND_DECODER ? "C2V4l2DecPoll" : "C2V4l2EncPoll"), 0, 0, 0);

    struct pollfd pfds[2] {};
    pfds[0].fd = mFd;
    pfds[0].events = POLLIN | POLLOUT | POLLRDNORM | POLLWRNORM | POLLPRI | POLLERR;
    pfds[1].fd = mWakeupFd;
    pfds[1].events = POLLIN | POLLERR;

    while (!mPollStop.load()) {
        struct timespec ts {};
        ts.tv_sec = 0;
        ts.tv_nsec = 100 * 1000 * 1000;  // 100ms poll timeout
        int rc = ::ppoll(pfds, 2, &ts, nullptr);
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
            ssize_t unused = ::read(mWakeupFd, &val, sizeof(val));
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
            while (::ioctl(mFd, VIDIOC_DQEVENT, &ev) == 0) {
                if (ev.type == V4L2_EVENT_MSM_VIDC_PORT_SETTINGS_CHANGED_INSUFFICIENT ||
                    ev.type == V4L2_EVENT_MSM_VIDC_PORT_SETTINGS_CHANGED_SUFFICIENT ||
                    ev.type == V4L2_EVENT_SOURCE_CHANGE) {
                    const uint32_t* ptr = reinterpret_cast<const uint32_t*>(ev.u.data);
                    V4l2ReconfigEvent re {};
                    re.insufficient =
                        (ev.type != V4L2_EVENT_MSM_VIDC_PORT_SETTINGS_CHANGED_SUFFICIENT);
                    if (ev.type != V4L2_EVENT_SOURCE_CHANGE) {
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
                    }
                    OPENC2_DEBUG("V4L2 PORT_SETTINGS_CHANGED(insuff=%d %ux%u bitDepth=%u picStruct=%u)",
                          re.insufficient ? 1 : 0, re.width, re.height, re.bitDepth, re.picStruct);
                    if (mCbs.onPortReconfig) mCbs.onPortReconfig(re);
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
        case V4L2_PIX_FMT_RGBA8888_UBWC:
            return PixFmt::RGBA_UBWC;
        case V4L2_PIX_FMT_NV12_UBWC:
            return PixFmt::VENUS_NV12_UBWC;
        case V4L2_PIX_FMT_NV12_TP10_UBWC:
            return PixFmt::VENUS_TP10_UBWC;
        case V4L2_PIX_FMT_NV12_P010_UBWC:
        case V4L2_PIX_FMT_SDE_Y_CBCR_H2V2_P010_VENUS:
            return PixFmt::VENUS_P010;
        case V4L2_PIX_FMT_NV12:
        case V4L2_PIX_FMT_NV12_128:
        case V4L2_PIX_FMT_NV12_512:
            return PixFmt::VENUS_NV12;
        default:
            return PixFmt::VENUS_NV12_UBWC;
    }
}

uint32_t V4l2Device::HalPixFmtToV4l2PixFmt(int32_t halFmt, bool isUbwc) {
    const uint32_t uf = static_cast<uint32_t>(halFmt);
    if (uf == PixFmt::HAL_UYVY) return V4L2_PIX_FMT_UYVY;
    if (uf == PixFmt::RGBA_UBWC) return V4L2_PIX_FMT_RGBA8888_UBWC;
    if (uf == PixFmt::HAL_RGBA_8888 || uf == PixFmt::HAL_RGBX_8888) {
        return isUbwc ? V4L2_PIX_FMT_RGBA8888_UBWC : V4L2_PIX_FMT_RGBA32;
    }
    if (uf == PixFmt::HAL_YCRCB_420_SP || uf == PixFmt::VENUS_NV21) {
        return V4L2_PIX_FMT_NV21;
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
}

size_t V4l2Device::BuildEncoderInputExtradata(const EncoderInputExtradata& in,
                                              void* dstBuf, size_t dstCap) {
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
}

}  // namespace openc2
