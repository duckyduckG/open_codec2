# Copyright 2026 Aman <duckyduckg65@gmail.com>
# SPDX-License-Identifier: Apache-2.0
# Distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND.
# See LICENSE for the full license text.

PRODUCT_PACKAGES += \
    openc2-platform-config \
    libOpenC2

ifeq ($(OPENC2_USE_AIDL),true)
PRODUCT_PACKAGES += \
    vendor.qti.media.c2-service
else
PRODUCT_PACKAGES += \
    vendor.qti.media.c2@1.0-service
endif

PRODUCT_VENDOR_PROPERTIES += \
    debug.stagefright.ccodec=4 \
    debug.stagefright.omx_default_rank=1000 \
    vendor.media.omx=0
