# OpenC2 Release Notes

**Version 2.0.0**

- [1] Bundled kernel 5.4 VIDC UAPI headers (`include/uapi/msm_vidc_utils.h`, `include/uapi/msm_media_info.h`) directly in the HAL and removed compile-time `OPENC2_VIDC_LEGACY` macros.
- [2] Added runtime platform detection in `OpenC2Platform` (`IsLegacyVenusLayout()`, `ApplyPlatformCaps()`) so a single universal `libOpenC2.so` selects 512x512 linear Venus alignment on default targets (kona/lahaina) and 128x32 on legacy targets (msmnile/sm8150, sm6150, sm7150, atoll, trinket, etc.).
- [3] Generalized `gen3meta` legacy firmware capability limits (`maxHierBLayers = 0`, `maxBFrames <= 1`, `maxLtrCount <= 4`, `maxHierPLayers <= 6`, slice bounds) across all legacy Venus layout targets while keeping SM8150 Venus ceilings isolated.
- [4] Logged active board platform and Venus linear layout on HAL startup (`platform=...`, `venus_layout=128x32|512x512`).
- [5] Renamed `OpenC2PlatformConfig` to `OpenC2VendorXML` and moved `OpenC2Menu.h` into `include/`.
- [6] Centralized pixel formats (`OpenC2PixelFormat.h`) and buffer layout math (`OpenC2BufferAlignment.{h,cpp}`) with pre-`QBUF` validation across FLEX batches, UBWC, YV12, RGBA/RGBX, gralloc offsets, and padded rows.
- [7] Loaded `libC2D2.so` and `libadreno_utils.so` at runtime via `dlopen` with linear non-secure RGBA CPU fallback.
- [8] Cached non-secure encoder destination GPU mappings (`c2dMapAddr`) keyed by inode with 4-field validation, 16-entry cap, and cleanup before slot teardown.
- [9] Added 10-bit and multi-format GPU C2D output targets (`TP10_UBWC`, `P010`, `NV21`, `YV12`) and hardware C2D mirror/flip (`C2D_TARGET_MIRROR_H/V`).
- [10] Fixed `OpenC2C2d::configureRgbaToYuv()` `mConfigured` ordering and added `DMA_BUF_IOCTL_SYNC` write synchronization (`beginWrite`/`endWrite`) in the `convertYuv()` CPU fallback.
- [11] Added FastCV NEON horizontal/vertical mirroring for linear NV12 frames with proper DMA-BUF cache synchronization.
- [12] Implemented dynamic decoder `output.delay` recalculation (`OpenC2DelayEstimator.h`, `OpenC2OutputDelay.h`) allowing delay to decrease across resolution changes (low-latency/thumbnail `[4, 24]`, <=4K floor `10`, cap `24`, >4K `-4` trim).
- [13] Fixed decoder pause feedback loop by returning `C2_OMITTED` for empty `FLAG_DROP_FRAME` pause signals, preserving retry deadlines across input wakes, and resuming promptly on buffer release or pool switch.
- [14] Tracked pool epochs across fetch, CAPTURE, and release callbacks, and counted outstanding and stashed Surface buffers against output budget.
- [15] Fixed permanent `mOutstandingOutputs` leak on non-Surface to Surface pool switches (`!stalePool` guard).
- [16] Fixed paused in-place Surface detach/reattach stalls (`waitingForSurface` now includes detached producers with in-flight work).
- [17] Fixed decoder C2D deinterlace and MPEG-2 staging unlock races with `flush_sm()`, `handlePortReconfig()`, and `mHwError`.
- [18] Fixed decoder config-callback use-after-free via `CallbackGuard` in `OpenC2Decoder`.
- [19] Fixed duplicate `FLAG_END_OF_STREAM` on single-buffer CSD+EOS (`mHasPendingNonEmptyEos` cleanup) and fixed `mTagToFrameIndex` leaks on timestamp/fallback matches.
- [20] Improved HEIC decoder sizing, `VIDIOC_G_FMT` error handling, decode-order timestamp preservation, and drain/EOS state cleanup on restart.
- [21] Added `!mHwError && !mDrainNoEosActive` guards inside decoder and encoder `pumpOutputLocked()` loops after unlocked `onWorkDone_nb()`.
- [22] Added `mFlushEpoch` guards around unlocked encoder C2D/YV12/mirror conversion and `onV4l2CaptureDq()` `fetchLinearBlock()`, and waited for pre-STREAMON conversion slots in `flush_sm()`.
- [23] Fixed encoder silent `C2Work` drop and deferred `mSentCsd = true` until `fetchLinearBlock()` succeeds and passes flush/error guards.
- [24] Fixed secure encoder `FLAG_END_OF_STREAM` drop when `>= 2` works are in flight (`lastOrphan = mInFlightWork.empty()`) and added `FLAG_INCOMPLETE` to separate secure CSD works.
- [25] Moved encoder free-slot check in `pumpOutputLocked()` ahead of `configUpdate`, one-shot LTR ioctls, and `IMapper::importBuffer()`.
- [26] Added Android CBR intra-refresh support (disabled by default; runtime-probed split cyclic/random controls with automatic fallback to legacy random control).
- [27] Generalized VP8 Hier-P/LTR and HEVC Hier-B probing across all platforms and fixed VP8 `maxLtr == 0` range bounds.
- [28] Added transient V4L2 control retries for bitrate, rate-mode, quality, and keyframe requests, and primed secure encoder CAPTURE after first input.
- [29] Replaced hardcoded profile/level fallback tables with live `VIDIOC_QUERYCTRL`/`VIDIOC_QUERYMENU` discovery (HEVC Main/High tiers, VP8 profile/version mapping, sparse menus, and interrupted query retry).
- [30] Added Codec2 shared VIDC session resource reporting and exclusions.
- [31] Fixed 14 vendor extension key-name mismatches in `OpenC2Interface` to match standard QTI Codec2 parameter keys.
- [32] Wired `qti-ext-enc-bitrate-mode` (`MBR_CFR`, `MBR_VFR`, `CBR_VFR`, and `BITRATE_CONST_SKIP_ALLOWED`), `VBVDelay`, `BaseLayerPid`, and H.264 loop-filter alpha/beta controls.
- [33] Added `V4l2Device::BuildEncoderInputExtradata()` for structured ROI QP maps, HDR10+ input extradata, and CVP metadata flattening, and wired decoder `C2StreamHdrDynamicMetadataInfo::output`.
- [34] Added `ParseVenusExtradata()` support for `PANSCAN_WINDOW`, `ASPECT_RATIO`, `INDEX(OUTPUT_CROP+MISR / ASPECT_RATIO / INPUT_CROP)`, `LTR_INFO`, and `HDR_HISTOGRAM`.
- [35] Added decoder gralloc metadata writes (`UPDATE_REFRESH_RATE`, `SET_VT_TIMESTAMP`), encoder gralloc reads (`GET_CVP_METADATA`, `GET_UBWC_CR_STATS_INFO`), and live `DisplayConfig::ClientInterface` (`libdisplayconfig.qti.so`) max refresh-rate query to cap decoder `UPDATE_REFRESH_RATE` cleanly.
- [36] Added `c2.qti.avc.encoder.secure` and `c2.qti.hevc.encoder.secure` to Lahaina XML and completed `BuildFallbackDescriptors` with `.low_latency`, `.encoder.secure`, `mpeg2.decoder.secure`, `hevc.encoder.cq`, and `heic.encoder`.
- [37] Added startup-only property-gated domain diagnostics (`vendor.debug.openc2.{all,flow,v4l2,enc,c2d,caps}`), runtime stats reporting (`vendor.qc2.log.stats.delay`), and `OpenC2StatsReporter`.
- [38] Added `OpenC2PerfController` (OSS POSIX `setpriority` boost on decoder/encoder worker threads plus optional `ro.vendor.extension_library` `perf_lock_acq`/`perf_lock_rel`/`perf_hint` hooks) and `OpenC2FilterRegistry` post-processing plugin hook interface.

**Version 1.0.0**

- [1] Initial open-source Qualcomm Venus V4L2 Codec2 HAL release.
