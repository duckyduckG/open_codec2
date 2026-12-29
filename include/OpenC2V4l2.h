/*
 * Copyright (C) 2026 Aman <duckyduckg65@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND.
 * See LICENSE for the full license text.
 */

#pragma once

// Wrap Venus device access, buffer queues, events and codec controls.

#include <C2Config.h>
#include <linux/videodev2.h>
#include <poll.h>
#ifdef OPENC2_MAINLINE
// Mainline Linux qcom-venus UAPI (no Qualcomm msm_vidc_utils.h dependency).
#include "uapi/mainline/v4l2_venus.h"
#else
// Bundled kernel 5.4 VIDC UAPI + mainline V4L2 fallback definitions.
#include "uapi/msm_vidc_utils.h"
#include "uapi/mainline/v4l2_venus.h"
#endif

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "OpenC2ColorUtils.h"
#include "OpenC2Registry.h"

#ifdef OPENC2_MAINLINE
// Neutral internal bit-depth / picture-structure / flush-flag constants when
// uapi/msm_vidc_utils.h is excluded by OPENC2_MAINLINE.
#ifndef MSM_VIDC_BIT_DEPTH_8
#define MSM_VIDC_BIT_DEPTH_8 0
#define MSM_VIDC_BIT_DEPTH_10 1
#endif
#ifndef MSM_VIDC_PIC_STRUCT_PROGRESSIVE
#define MSM_VIDC_PIC_STRUCT_PROGRESSIVE 0
#define MSM_VIDC_PIC_STRUCT_MAYBE_INTERLACED 1
#endif
#ifndef V4L2_EVENT_MSM_VIDC_SYS_ERROR
#define V4L2_EVENT_MSM_VIDC_SYS_ERROR 0x08000008
#define V4L2_EVENT_MSM_VIDC_HW_OVERLOAD 0x0800000a
#define V4L2_EVENT_MSM_VIDC_MAX_CLIENTS 0x0800000b
#define V4L2_EVENT_MSM_VIDC_HW_UNSUPPORTED 0x0800000c
#endif
#ifndef V4L2_CID_MPEG_MSM_VIDC_BASE
#define V4L2_CID_MPEG_MSM_VIDC_BASE 0x00992000
#endif
#endif  // OPENC2_MAINLINE

// V4L2 Venus flush commands & flags (from Qualcomm msm_vidc kernel 5.4 UAPI)
// Split intra-refresh controls may be available at runtime with older build headers.
#ifndef V4L2_CID_MPEG_VIDC_INTRA_REFRESH_PERIOD
#define V4L2_CID_MPEG_VIDC_INTRA_REFRESH_PERIOD (V4L2_CID_MPEG_MSM_VIDC_BASE + 11)
#endif
#ifndef V4L2_CID_MPEG_VIDEO_VIDC_INTRA_REFRESH_TYPE
#define V4L2_CID_MPEG_VIDEO_VIDC_INTRA_REFRESH_TYPE (V4L2_CID_MPEG_MSM_VIDC_BASE + 12)
enum v4l2_mpeg_vidc_ir_type {
    V4L2_MPEG_VIDEO_VIDC_INTRA_REFRESH_RANDOM = 0,
    V4L2_MPEG_VIDEO_VIDC_INTRA_REFRESH_CYCLIC = 1,
};
#endif
#ifndef V4L2_CMD_FLUSH
#define V4L2_CMD_FLUSH 4
#endif
#ifndef V4L2_CMD_FLUSH_OUTPUT
#define V4L2_CMD_FLUSH_OUTPUT (1 << 0)
#endif
#ifndef V4L2_CMD_FLUSH_CAPTURE
#define V4L2_CMD_FLUSH_CAPTURE (1 << 1)
#endif
#ifndef V4L2_BUF_FLAG_CODECCONFIG
#define V4L2_BUF_FLAG_CODECCONFIG 0x01000000
#endif
#ifndef V4L2_BUF_FLAG_DATA_CORRUPT
#define V4L2_BUF_FLAG_DATA_CORRUPT 0x04000000
#endif
#ifndef V4L2_BUF_FLAG_DATACORRUPT
#define V4L2_BUF_FLAG_DATACORRUPT V4L2_BUF_FLAG_DATA_CORRUPT
#endif
#ifndef V4L2_BUF_INPUT_UNSUPPORTED
#define V4L2_BUF_INPUT_UNSUPPORTED 0x08000000
#endif
#ifndef V4L2_BUF_FLAG_INPUT_UNSUPPORTED
#define V4L2_BUF_FLAG_INPUT_UNSUPPORTED V4L2_BUF_INPUT_UNSUPPORTED
#endif
#ifndef V4L2_BUF_FLAG_EOS
#define V4L2_BUF_FLAG_EOS 0x10000000
#endif
#ifndef V4L2_BUF_FLAG_READONLY
#define V4L2_BUF_FLAG_READONLY 0x20000000
#endif
#ifndef V4L2_BUF_FLAG_PERF_MODE
#define V4L2_BUF_FLAG_PERF_MODE 0x40000000
#endif

namespace openc2 {

enum class V4l2BackendKind : uint32_t {
    Unknown = 0,
    MsmVidc,        // Downstream Qualcomm msm_vidc (kernel 5.4+)
    MainlineVenus,  // Mainline Linux drivers/media/platform/qcom/venus ("qcom-venus")
};

struct V4l2NodeInfo {
    std::string path;
    V4l2BackendKind backend = V4l2BackendKind::Unknown;
    bool valid() const { return !path.empty() && backend != V4l2BackendKind::Unknown; }
};

// Injectable V4L2 syscall transport (defaults to POSIX syscalls; overridden in host tests).
struct V4l2Ops {
    int (*openFn)(const char* path, int flags) = nullptr;
    int (*closeFn)(int fd) = nullptr;
    int (*ioctlFn)(int fd, unsigned long req, void* arg) = nullptr;
    int (*ppollFn)(struct pollfd* fds, unsigned long nfds,
                   const struct timespec* tmo, const sigset_t* sigmask) = nullptr;
    int (*eventfdFn)(unsigned int initval, int flags) = nullptr;
    ssize_t (*readFn)(int fd, void* buf, size_t count) = nullptr;
    ssize_t (*writeFn)(int fd, const void* buf, size_t count) = nullptr;
    std::vector<std::string> (*listNodesFn)() = nullptr;
};

const V4l2Ops& GetV4l2Ops();
void SetV4l2OpsForTesting(const V4l2Ops* ops);

struct V4l2PlaneInfo {
    uint32_t bytesused = 0;
    uint32_t length = 0;
    uint32_t dataOffset = 0;
    int fd = -1;
    uint32_t tag1 = 0;
    uint32_t tag2 = 0;
};

struct V4l2DqBufEvent {
    uint32_t index = 0;
    uint32_t flags = 0;
    int64_t timestampUs = 0;
    uint32_t numPlanes = 0;
    V4l2PlaneInfo planes[2] {};
};

struct V4l2ReconfigEvent {
    bool insufficient = true;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t bitDepth = MSM_VIDC_BIT_DEPTH_8;
    uint32_t picStruct = MSM_VIDC_PIC_STRUCT_PROGRESSIVE;
    uint32_t colorSpace = 0;
    uint32_t fwMinCount = 0;
    uint32_t cropLeft = 0;
    uint32_t cropTop = 0;
    uint32_t cropWidth = 0;
    uint32_t cropHeight = 0;
};

struct DecodedExtradata {
    bool hasCrop = false;
    uint32_t cropLeft = 0;
    uint32_t cropTop = 0;
    uint32_t cropWidth = 0;
    uint32_t cropHeight = 0;

    bool hasColorAspects = false;
    C2ColorAspectsStruct colorAspects {};

    bool hasHdrStatic = false;
    C2HdrStaticMetadataStruct hdrStatic {};

    bool hasHdr10Plus = false;
    std::vector<uint8_t> hdr10Plus;

    bool hasTimestamp = false;
    int64_t timestampUs = 0;

    bool hasFrameQp = false;
    uint32_t frameQp = 0;

    bool hasFrameRate = false;
    uint32_t frameRateQ16 = 0;

    uint32_t concealedMbs = 0;
    uint32_t frameBits = 0;
    uint32_t headerBits = 0;
    bool isS3d = false;

    bool isInterlaced = false;
    bool dataCorrupt = false;

    bool hasPanScan = false;
    uint32_t panScanLeft = 0;
    uint32_t panScanTop = 0;
    uint32_t panScanWidth = 0;
    uint32_t panScanHeight = 0;

    bool hasAspectRatio = false;
    uint32_t aspectWidth = 0;
    uint32_t aspectHeight = 0;

    bool hasLtrInfo = false;
    uint32_t ltrIndex = 0;

    bool hasMisr = false;
    uint32_t misrDpbLuma[8] {};
    uint32_t misrOpbLuma[8] {};

    bool hasHdrHistogram = false;
    std::vector<uint32_t> hdrHistogram;
};

struct EncoderInputExtradata {
    bool hasRoi = false;
    int32_t roiUpperQpOffset = 0;
    int32_t roiLowerQpOffset = 0;
    std::vector<uint8_t> roiQpMap;

    bool hasHdr10Plus = false;
    std::vector<uint8_t> hdr10Plus;

    bool hasCvp = false;
    std::vector<uint8_t> cvpPayload;
};

struct V4l2PollCallbacks {
    std::function<void(const V4l2DqBufEvent&)> onOutputDq;
    std::function<void(const V4l2DqBufEvent&)> onCaptureDq;
    std::function<void(const V4l2ReconfigEvent&)> onPortReconfig;
    std::function<void()> onEosEvent;
    std::function<void(uint32_t flushFlags)> onFlushDone;
    std::function<void(int fd, uint32_t offset)> onReleaseBufferRef;
    std::function<void(uint32_t index, int fd, int64_t tsUs)> onReleaseUnqueuedBuf;
    std::function<void(uint32_t eventType)> onFatalError;
};

// Direct V4L2 Venus device wrapper using V4L2_MEMORY_DMABUF and non-blocking ppoll + eventfd wakeup.
class V4l2Device {
public:
    V4l2Device() = default;
    ~V4l2Device();

    V4l2Device(const V4l2Device&) = delete;
    V4l2Device& operator=(const V4l2Device&) = delete;

    bool open(C2Component::kind_t kind);
    void close();
    bool isOpen() const { return mFd >= 0; }
    int fd() const { return mFd; }
    V4l2BackendKind backendKind() const { return mBackend; }
    bool isMainlineVenus() const { return mBackend == V4l2BackendKind::MainlineVenus; }

    static V4l2NodeInfo DiscoverNode(bool isDecoder);

    bool setCtrl(uint32_t id, int32_t value);
    bool setCtrl64(uint32_t id, int64_t value);
    bool setIntraRefreshPeriod(int32_t frames, bool preferCyclic);
    bool getCtrl(uint32_t id, int32_t* outValue);
    bool queryCtrl(uint32_t id, struct v4l2_queryctrl* outQc);

    bool setFmt(enum v4l2_buf_type type, uint32_t width, uint32_t height,
                uint32_t pixelformat, struct v4l2_format* outFmt = nullptr,
                const V4l2Colorimetry* colorimetry = nullptr);
    bool getFmt(enum v4l2_buf_type type, struct v4l2_format* outFmt);
    bool getCrop(enum v4l2_buf_type type, uint32_t* left, uint32_t* top,
                 uint32_t* width, uint32_t* height);
    bool setCrop(enum v4l2_buf_type type, uint32_t left, uint32_t top,
                 uint32_t width, uint32_t height);
    bool setEncHdrStaticInfo(const C2HdrStaticMetadataStruct& hdr);
    bool setEncSarInfo(uint32_t sarWidth, uint32_t sarHeight);
    bool setFrameRate(float fps);
    bool setOperatingRate(float fps);

    // Always uses V4L2_MEMORY_DMABUF.
    bool reqBufs(enum v4l2_buf_type type, uint32_t count, uint32_t* actualCount = nullptr);

    bool qBufOutput(uint32_t index, int fd, uint32_t dataOffset, uint32_t payloadLen,
                    uint32_t allocLen, int64_t timestampUs, uint32_t flags, uint32_t tag1 = 0,
                    int extraFd = -1, uint32_t extraPayloadLen = 0, uint32_t extraAllocLen = 0);
    bool qBufCapture(uint32_t index, int fd, uint32_t allocLen,
                     int extraFd = -1, uint32_t extraLen = 0);

    bool streamOn(enum v4l2_buf_type type);
    bool streamOff(enum v4l2_buf_type type);
    bool isStreaming(enum v4l2_buf_type type) const;

    bool flush(uint32_t flushFlags);
    bool sendStopCmd();
    bool sendStartCmd();

    bool startPollThread(V4l2PollCallbacks cbs, uint32_t captureNumPlanes);
    void setCaptureNumPlanes(uint32_t numPlanes);
    void stopPollThread();

    // Format & color conversion helpers
    static uint32_t CodecTypeToV4l2PixFmt(CodecType type);
    static uint32_t V4l2PixFmtToHalPixFmt(uint32_t v4l2Fmt);
    static uint32_t HalPixFmtToV4l2PixFmt(int32_t halFmt, bool isUbwc);
    static const char* V4l2PixFmtName(uint32_t v4l2Fmt);
    static const char* HalPixFmtName(uint32_t halFmt);
    static void ParseVenusExtradata(const void* data, size_t maxBytes, DecodedExtradata* out);
    static size_t BuildEncoderInputExtradata(const EncoderInputExtradata& in,
                                             void* dstBuf, size_t dstCap);

private:
    bool subscribeEvents();
    bool dequeueBuffer(v4l2_buf_type type, uint32_t numPlanes, V4l2DqBufEvent& ev);
    void pollLoop();

    int mFd = -1;
    V4l2BackendKind mBackend = V4l2BackendKind::Unknown;
    bool mStopQueuesEos = false;
    int mWakeupFd = -1;
    C2Component::kind_t mKind = C2Component::KIND_OTHER;

    std::atomic<bool> mOutputStreaming {false};
    std::atomic<bool> mCaptureStreaming {false};
    std::atomic<uint32_t> mOutputNumPlanes {1};
    std::atomic<uint32_t> mCaptureNumPlanes {1};
    std::atomic<bool> mPollStop {false};

    V4l2PollCallbacks mCbs;
    std::thread mPollThread;
};

}  // namespace openc2
