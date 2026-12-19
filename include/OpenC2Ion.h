/*
 * Copyright (C) 2026 Aman <duckyduckg65@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND.
 * See LICENSE for the full license text.
 */

#pragma once

// Allocate codec DMA-BUFs through the legacy ION allocator.

#include <cstddef>

#include "OpenC2Debug.h"

namespace openc2 {

int AllocateIonBuffer(size_t bytes, size_t alignment, bool cached);

}  // namespace openc2
