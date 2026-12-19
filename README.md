# OpenC2

Open-source Qualcomm Venus V4L2 Codec2 HAL (`libOpenC2` + `vendor.qti.media.c2@1.0-service`, with optional AIDL `vendor.qti.media.c2-service`) for `msm_vidc` targets (`msmnile`, `kona`, `lahaina`, and compatible V4L2 Venus platforms).

## Version and Support

- **Current version:** `v2.0.0`.
- **Kernel support:** Qcom kernel 5.4+ (`msm_vidc` V4L2) only.

## Features

- Native V4L2 `/dev/video32` (decoder) and `/dev/video33` (encoder) implementation.
- HIDL 1.0 `android.hardware.media.c2@1.0::IComponentStore/default` service (`vendor.qti.media.c2@1.0-service`, default) and optional AIDL `android.hardware.media.c2.IComponentStore/default` service (`vendor.qti.media.c2-service`).
- Zero-copy `V4L2_MEMORY_DMABUF` buffer passing (ION by default, optional DMA-BUF heaps), Widevine L1 secure playback, HDR10/HDR10+ metadata, and `libC2D2` RGBA-to-YUV conversion / bob deinterlace.
- Runtime capability probing via V4L2 (`VIDIOC_ENUM_FRAMESIZES`, `VIDIOC_QUERYCTRL`, `VIDIOC_QUERYMENU`) and XML-driven codec/platform configuration.

## Device Tree Integration

Place this repository at `external/openc2` and inherit it in your device makefile:

```makefile
$(call inherit-product, external/openc2/configs/openc2-product.mk)
```

The product installs the following components.

- `libOpenC2` and `vendor.qti.media.c2@1.0-service` (HIDL 1.0 default, with init `.rc`, VINTF manifest, and seccomp policies)
- To install the optional AIDL service (`vendor.qti.media.c2-service`) instead, set `OPENC2_USE_AIDL := true` before inheriting `openc2-product.mk`
- `debug.stagefright.ccodec=4`, `debug.stagefright.omx_default_rank=1000`, and `vendor.media.omx=0` vendor properties

Soong selects the XMLs for `/vendor/etc` using `TARGET_BOARD_PLATFORM`. For `msmnile`, `kona`, and `lahaina`, it installs the codec list, performance limits, and system properties from `configs/<platform>/`. Other platforms receive the generic `system_properties.xml` and can supply codec XMLs in the device tree. To ship another platform’s XMLs with OpenC2, add its file list to `openc2-platform-config` in `Android.bp`.

### Optional Board Overrides (`BoardConfig.mk`)

Not needed for default ION + `mapper@3.0` targets (such as `msmnile`). Only set these in `BoardConfig.mk` if your target uses DMA-BUF heaps (`5.10+` GKI) or `IMapper@4.0`:

```makefile
SOONG_CONFIG_NAMESPACES += openc2
SOONG_CONFIG_openc2 += use_dma_heap gralloc_mapper_version
SOONG_CONFIG_openc2_use_dma_heap := true
SOONG_CONFIG_openc2_gralloc_mapper_version := 4
```

## Platform Properties

| Property | Default | `msmnile` / legacy | Description |
| --- | :---: | :---: | --- |
| `vidc_enc_linear_color_format` | `0` | `0` | Bitmask (`1`: 8-bit linear, `2`: 10-bit linear, `0`: UBWC) |
| `vidc_enc_input_ubwc_usage` | `1` | `0` | Advertise UBWC usage on 8-bit encoder input |
| `vidc_dec_mpeg2_ubwc_only` | `0` | `1` | Negotiate PRIMARY `NV12_UBWC` + C2D readback for MPEG-2 |
| `vidc_dec_vp8_legacy_only` | `0` | `1` | Legacy VP8 firmware mode (PRIMARY `NV12_UBWC` + C2D readback / linear guard) |
| `vidc_enc_disable_10bit_hevc` | `0` | `1` | Omit 10-bit HEVC encoder profiles and formats |
| `vidc_disable_hdr` | `0` | `0` | Bitmask (`1`: decoder, `2`: encoder, `3`: both) to disable HDR profiles |

## Debug Properties

All debug properties are disabled by default and read once at HAL service startup (`setprop <prop> 1` followed by restarting the Codec2 HAL service).

| Property | Values | Description |
| --- | :---: | --- |
| `vendor.debug.openc2.all` | `0` / `1` | Master switch to enable all debug domains below |
| `vendor.debug.openc2.flow` | `0` / `1` | Decoder buffer-flow, Surface pool, and stall diagnostics (falls back to `log.tag.OpenC2Flow=DEBUG` if unset) |
| `vendor.debug.openc2.v4l2` | `0` / `1` | V4L2 device open, format, control, flush, and event traces |
| `vendor.debug.openc2.enc` | `0` / `1` | Encoder flush epoch, conversion, and capture-dequeue traces |
| `vendor.debug.openc2.c2d` | `0` / `1` | GPU C2D destination map cache and conversion traces |
| `vendor.debug.openc2.caps` | `0` / `1` | Hardware capability probing and platform cap limit traces |

## License

Copyright 2026 Aman <duckyduckg65@gmail.com>. Licensed under [Apache 2.0](LICENSE). See [NOTICE](NOTICE) for third-party notices.
