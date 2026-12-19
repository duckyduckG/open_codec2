/*
 * Copyright (C) 2026 Aman <duckyduckg65@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND.
 * See LICENSE for the full license text.
 */

#pragma once

// Allocate a DMA-BUF from a system heap and report the cache policy used.

#include <cstddef>

#include "OpenC2Debug.h"

namespace openc2 {

int AllocateDmaHeapBuffer(size_t bytes, bool& cached);

}  // namespace openc2
