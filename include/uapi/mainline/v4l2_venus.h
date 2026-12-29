/*
 * Copyright (C) 2026 Aman <duckyduckg65@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND.
 * See LICENSE for the full license text.
 */

#pragma once

// Upstream Linux mainline V4L2 Venus (drivers/media/platform/qcom/venus) UAPI
// definitions verified against Linux 6.1 include/uapi/linux/v4l2-controls.h
// and videodev2.h. Guarded with #ifndef so newer kernel/AOSP headers take
// precedence when present.

#include <linux/videodev2.h>

#ifndef V4L2_CID_CODEC_BASE
#define V4L2_CID_CODEC_BASE V4L2_CID_MPEG_BASE
#endif

#ifndef V4L2_CID_COLORIMETRY_CLASS_BASE
#define V4L2_CID_COLORIMETRY_CLASS_BASE (0x00a50000 | 0x900)
#endif

// Mainline Venus pixel formats (drivers/media/platform/qcom/venus/vdec.c)
#ifndef V4L2_PIX_FMT_P010
#define V4L2_PIX_FMT_P010 v4l2_fourcc('P', '0', '1', '0')
#endif
#ifndef V4L2_PIX_FMT_QC08C
#define V4L2_PIX_FMT_QC08C v4l2_fourcc('Q', '0', '8', 'C')
#endif
#ifndef V4L2_PIX_FMT_QC10C
#define V4L2_PIX_FMT_QC10C v4l2_fourcc('Q', '1', '0', 'C')
#endif

// Upstream Linux V4L2_CID_MPEG_VIDEO_BITRATE_MODE values (distinct from msm_vidc CQ=5)
static constexpr int32_t kMainlineBitrateModeVbr = 0;
static constexpr int32_t kMainlineBitrateModeCbr = 1;
static constexpr int32_t kMainlineBitrateModeCq  = 2;

// Upstream Linux 6.1 codec controls (include/uapi/linux/v4l2-controls.h)
#ifndef V4L2_CID_MPEG_VIDEO_BASELAYER_PRIORITY_ID
#define V4L2_CID_MPEG_VIDEO_BASELAYER_PRIORITY_ID (V4L2_CID_CODEC_BASE + 230)
#endif
#ifndef V4L2_CID_MPEG_VIDEO_LTR_COUNT
#define V4L2_CID_MPEG_VIDEO_LTR_COUNT (V4L2_CID_CODEC_BASE + 232)
#endif
#ifndef V4L2_CID_MPEG_VIDEO_FRAME_LTR_INDEX
#define V4L2_CID_MPEG_VIDEO_FRAME_LTR_INDEX (V4L2_CID_CODEC_BASE + 233)
#endif
#ifndef V4L2_CID_MPEG_VIDEO_USE_LTR_FRAMES
#define V4L2_CID_MPEG_VIDEO_USE_LTR_FRAMES (V4L2_CID_CODEC_BASE + 234)
#endif
#ifndef V4L2_CID_MPEG_VIDEO_DEC_CONCEAL_COLOR
#define V4L2_CID_MPEG_VIDEO_DEC_CONCEAL_COLOR (V4L2_CID_CODEC_BASE + 235)
#endif
#ifndef V4L2_CID_MPEG_VIDEO_INTRA_REFRESH_PERIOD
#define V4L2_CID_MPEG_VIDEO_INTRA_REFRESH_PERIOD (V4L2_CID_CODEC_BASE + 236)
#endif
#ifndef V4L2_CID_MPEG_VIDEO_INTRA_REFRESH_PERIOD_TYPE
#define V4L2_CID_MPEG_VIDEO_INTRA_REFRESH_PERIOD_TYPE (V4L2_CID_CODEC_BASE + 237)
enum v4l2_mpeg_video_intra_refresh_period_type {
    V4L2_CID_MPEG_VIDEO_INTRA_REFRESH_PERIOD_TYPE_RANDOM = 0,
    V4L2_CID_MPEG_VIDEO_INTRA_REFRESH_PERIOD_TYPE_CYCLIC = 1,
};
#endif
#ifndef V4L2_CID_MPEG_VIDEO_MPEG2_LEVEL
#define V4L2_CID_MPEG_VIDEO_MPEG2_LEVEL (V4L2_CID_CODEC_BASE + 270)
enum v4l2_mpeg_video_mpeg2_level {
    V4L2_MPEG_VIDEO_MPEG2_LEVEL_LOW       = 0,
    V4L2_MPEG_VIDEO_MPEG2_LEVEL_MAIN      = 1,
    V4L2_MPEG_VIDEO_MPEG2_LEVEL_HIGH_1440 = 2,
    V4L2_MPEG_VIDEO_MPEG2_LEVEL_HIGH      = 3,
};
#endif
#ifndef V4L2_CID_MPEG_VIDEO_MPEG2_PROFILE
#define V4L2_CID_MPEG_VIDEO_MPEG2_PROFILE (V4L2_CID_CODEC_BASE + 271)
enum v4l2_mpeg_video_mpeg2_profile {
    V4L2_MPEG_VIDEO_MPEG2_PROFILE_SIMPLE             = 0,
    V4L2_MPEG_VIDEO_MPEG2_PROFILE_MAIN               = 1,
    V4L2_MPEG_VIDEO_MPEG2_PROFILE_SNR_SCALABLE       = 2,
    V4L2_MPEG_VIDEO_MPEG2_PROFILE_SPATIALLY_SCALABLE = 3,
    V4L2_MPEG_VIDEO_MPEG2_PROFILE_HIGH               = 4,
    V4L2_MPEG_VIDEO_MPEG2_PROFILE_MULTIVIEW          = 5,
};
#endif
#ifndef V4L2_CID_MPEG_VIDEO_VP9_LEVEL
#define V4L2_CID_MPEG_VIDEO_VP9_LEVEL (V4L2_CID_CODEC_BASE + 513)
enum v4l2_mpeg_video_vp9_level {
    V4L2_MPEG_VIDEO_VP9_LEVEL_1_0 = 0,
    V4L2_MPEG_VIDEO_VP9_LEVEL_1_1 = 1,
    V4L2_MPEG_VIDEO_VP9_LEVEL_2_0 = 2,
    V4L2_MPEG_VIDEO_VP9_LEVEL_2_1 = 3,
    V4L2_MPEG_VIDEO_VP9_LEVEL_3_0 = 4,
    V4L2_MPEG_VIDEO_VP9_LEVEL_3_1 = 5,
    V4L2_MPEG_VIDEO_VP9_LEVEL_4_0 = 6,
    V4L2_MPEG_VIDEO_VP9_LEVEL_4_1 = 7,
    V4L2_MPEG_VIDEO_VP9_LEVEL_5_0 = 8,
    V4L2_MPEG_VIDEO_VP9_LEVEL_5_1 = 9,
    V4L2_MPEG_VIDEO_VP9_LEVEL_5_2 = 10,
    V4L2_MPEG_VIDEO_VP9_LEVEL_6_0 = 11,
    V4L2_MPEG_VIDEO_VP9_LEVEL_6_1 = 12,
    V4L2_MPEG_VIDEO_VP9_LEVEL_6_2 = 13,
};
#endif
#ifndef V4L2_CID_MPEG_VIDEO_CONSTANT_QUALITY
#define V4L2_CID_MPEG_VIDEO_CONSTANT_QUALITY (V4L2_CID_CODEC_BASE + 645)
#endif
#ifndef V4L2_CID_MPEG_VIDEO_FRAME_SKIP_MODE
#define V4L2_CID_MPEG_VIDEO_FRAME_SKIP_MODE (V4L2_CID_CODEC_BASE + 646)
enum v4l2_mpeg_video_frame_skip_mode {
    V4L2_MPEG_VIDEO_FRAME_SKIP_MODE_DISABLED    = 0,
    V4L2_MPEG_VIDEO_FRAME_SKIP_MODE_LEVEL_LIMIT = 1,
    V4L2_MPEG_VIDEO_FRAME_SKIP_MODE_BUF_LIMIT   = 2,
};
#endif
#ifndef V4L2_CID_MPEG_VIDEO_DEC_DISPLAY_DELAY
#define V4L2_CID_MPEG_VIDEO_DEC_DISPLAY_DELAY (V4L2_CID_CODEC_BASE + 653)
#endif
#ifndef V4L2_CID_MPEG_VIDEO_DEC_DISPLAY_DELAY_ENABLE
#define V4L2_CID_MPEG_VIDEO_DEC_DISPLAY_DELAY_ENABLE (V4L2_CID_CODEC_BASE + 654)
#endif

// Upstream Linux HDR10 colorimetry extended controls
#ifndef V4L2_CID_COLORIMETRY_HDR10_CLL_INFO
#define V4L2_CID_COLORIMETRY_HDR10_CLL_INFO (V4L2_CID_COLORIMETRY_CLASS_BASE + 0)
struct v4l2_ctrl_hdr10_cll_info {
    __u16 max_content_light_level;
    __u16 max_pic_average_light_level;
};
#endif
#ifndef V4L2_CID_COLORIMETRY_HDR10_MASTERING_DISPLAY
#define V4L2_CID_COLORIMETRY_HDR10_MASTERING_DISPLAY (V4L2_CID_COLORIMETRY_CLASS_BASE + 1)
struct v4l2_ctrl_hdr10_mastering_display {
    __u16 display_primaries_x[3];
    __u16 display_primaries_y[3];
    __u16 white_point_x;
    __u16 white_point_y;
    __u32 max_display_mastering_luminance;
    __u32 min_display_mastering_luminance;
};
#endif
